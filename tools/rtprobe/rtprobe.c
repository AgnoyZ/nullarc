/* SPDX-License-Identifier: MIT */
/*
 * rtprobe — RDNA3 / RADV hardware ray tracing probe for the 780M.
 *
 * Builds a real BLAS (one triangle) and a TLAS (one instance) on the live
 * RADV Darwin device, dispatches a grid of VK_KHR_ray_query rays from a
 * compute shader, reads the results back, and compares every pixel with an
 * analytic ray/triangle intersection computed on the CPU
 * (rtprobe_analytic.h). A run is accepted only when 100% of the pixels agree
 * on hit/miss and the barycentrics are within tolerance.
 *
 * The probe never touches the NVMTL plugin, a kext, EFI or the GPU firmware.
 * It refuses to run unless RADV_PERFTEST contains the documented wave32 pin
 * (RTPROBE_ALLOW_UNPINNED=1 overrides for an explicit experiment).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <vulkan/vulkan.h>

#include "rtprobe_analytic.h"

/* Documented live pin: keep NN/CoreML and RT work on Wave32. */
#define RTPROBE_WAVE_PIN "cswave" "32"
#include "rayquery_spv.h"

#define CHECK(expr)                                                          \
    do {                                                                     \
        VkResult r_ = (expr);                                                \
        if (r_ != VK_SUCCESS) {                                              \
            fprintf(stderr, "%s -> %d (%s:%d)\n", #expr, (int)r_, __FILE__,  \
                    __LINE__);                                               \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static VkInstance g_inst;
static VkPhysicalDevice g_pd;
static VkDevice g_dev;
static VkQueue g_queue;
static VkCommandPool g_pool;

static PFN_vkGetBufferDeviceAddressKHR p_get_bda;
static PFN_vkGetAccelerationStructureDeviceAddressKHR p_get_as_addr;
static PFN_vkCreateAccelerationStructureKHR p_create_as;
static PFN_vkDestroyAccelerationStructureKHR p_destroy_as;
static PFN_vkGetAccelerationStructureBuildSizesKHR p_as_sizes;
static PFN_vkCmdBuildAccelerationStructuresKHR p_cmd_build_as;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
    void *map;
} buf_t;

static buf_t buf_new(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props)
{
    buf_t b;
    memset(&b, 0, sizeof b);
    b.size = size;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
    };
    CHECK(vkCreateBuffer(g_dev, &bci, NULL, &b.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, b.buf, &mr);
    uint32_t mt = mem_type(mr.memoryTypeBits, props);
    if (mt == UINT32_MAX) {
        fprintf(stderr, "no memory type for %llu-byte buffer, flags 0x%x\n",
                (unsigned long long)size, (unsigned)props);
        exit(1);
    }
    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    CHECK(vkAllocateMemory(g_dev, &mai, NULL, &b.mem));
    CHECK(vkBindBufferMemory(g_dev, b.buf, b.mem, 0));
    if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        CHECK(vkMapMemory(g_dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map));
    return b;
}

static void buf_free(buf_t *b)
{
    if (b->map)
        vkUnmapMemory(g_dev, b->mem);
    if (b->buf)
        vkDestroyBuffer(g_dev, b->buf, NULL);
    if (b->mem)
        vkFreeMemory(g_dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static VkDeviceAddress buffer_address(VkBuffer b)
{
    VkBufferDeviceAddressInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = b,
    };
    return p_get_bda(g_dev, &info);
}

typedef void (*record_fn)(VkCommandBuffer cb, void *user);

static void one_time_submit(record_fn record, void *user)
{
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(g_dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK(vkBeginCommandBuffer(cb, &bi));
    record(cb, user);
    CHECK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(g_dev, &fci, NULL, &fence));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    CHECK(vkQueueSubmit(g_queue, 1, &si, fence));
    VkResult wr = vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 10000000000ull);
    vkDestroyFence(g_dev, fence, NULL);
    vkFreeCommandBuffers(g_dev, g_pool, 1, &cb);
    if (wr != VK_SUCCESS) {
        fprintf(stderr, "queue submission did not complete: %d\n", (int)wr);
        exit(1);
    }
}

/* ---------------------------------------------------------------- geometry */

static const float k_v0[3] = {-0.5f, -0.5f, 0.0f};
static const float k_v1[3] = {0.5f, -0.5f, 0.0f};
static const float k_v2[3] = {0.0f, 0.5f, 0.0f};

typedef struct {
    VkAccelerationStructureKHR as;
    buf_t storage;
    buf_t scratch;
    VkDeviceAddress addr;
    VkDeviceAddress scratch_base;
    uint32_t scratch_align;
} as_t;

static VkDeviceAddress aligned_scratch(as_t *a, VkDeviceSize build_size, VkPhysicalDeviceAccelerationStructurePropertiesKHR *asp)
{
    a->scratch_align = asp->minAccelerationStructureScratchOffsetAlignment
                           ? asp->minAccelerationStructureScratchOffsetAlignment
                           : 1;
    a->scratch = buf_new(build_size + a->scratch_align,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    a->scratch_base = buffer_address(a->scratch.buf);
    VkDeviceAddress addr = a->scratch_base;
    return (addr + a->scratch_align - 1) & ~(VkDeviceAddress)(a->scratch_align - 1);
}

static void record_blas(VkCommandBuffer cb, void *user)
{
    VkAccelerationStructureBuildGeometryInfoKHR *bi = user;
    VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = 1};
    const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
    p_cmd_build_as(cb, 1, bi, &prange);
}

static as_t build_blas(void)
{
    as_t a;
    memset(&a, 0, sizeof a);

    float verts[9] = {
        k_v0[0], k_v0[1], k_v0[2],
        k_v1[0], k_v1[1], k_v1[2],
        k_v2[0], k_v2[1], k_v2[2],
    };
    buf_t vb = buf_new(sizeof verts,
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                           VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    memcpy(vb.map, verts, sizeof verts);

    VkAccelerationStructureGeometryKHR geo = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.triangles = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
            .vertexData.deviceAddress = buffer_address(vb.buf),
            .vertexStride = 3 * sizeof(float),
            .maxVertex = 2,
            .indexType = VK_INDEX_TYPE_NONE_KHR,
        },
    };
    uint32_t prim_count = 1;
    VkAccelerationStructureBuildGeometryInfoKHR bi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = &geo,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    p_as_sizes(g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &prim_count, &sizes);
    printf("blas: size %llu scratch %llu\n", (unsigned long long)sizes.accelerationStructureSize,
           (unsigned long long)sizes.buildScratchSize);
    if (sizes.accelerationStructureSize == 0 || sizes.buildScratchSize == 0) {
        fprintf(stderr, "BLAS build sizes are zero: RADV returned no storage for a triangle\n");
        exit(1);
    }

    a.storage = buf_new(sizes.accelerationStructureSize,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkAccelerationStructureCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = a.storage.buf,
        .offset = 0,
        .size = sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    CHECK(p_create_as(g_dev, &ci, NULL, &a.as));

    VkPhysicalDeviceAccelerationStructurePropertiesKHR asp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &asp,
    };
    vkGetPhysicalDeviceProperties2(g_pd, &p2);
    VkDeviceAddress scratch = aligned_scratch(&a, sizes.buildScratchSize, &asp);

    VkAccelerationStructureBuildGeometryInfoKHR build = bi;
    build.dstAccelerationStructure = a.as;
    build.scratchData.deviceAddress = scratch;
    one_time_submit(record_blas, &build);

    VkAccelerationStructureDeviceAddressInfoKHR ai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = a.as,
    };
    a.addr = p_get_as_addr(g_dev, &ai);
    printf("blas: device address 0x%llx\n", (unsigned long long)a.addr);
    if (a.addr == 0) {
        fprintf(stderr, "BLAS device address is zero\n");
        exit(1);
    }
    vkDestroyBuffer(g_dev, vb.buf, NULL);
    vkFreeMemory(g_dev, vb.mem, NULL);
    return a;
}

static void record_tlas(VkCommandBuffer cb, void *user)
{
    VkAccelerationStructureBuildGeometryInfoKHR *bi = user;
    VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = 1};
    const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
    p_cmd_build_as(cb, 1, bi, &prange);
}

static as_t build_tlas(VkDeviceAddress blas_addr)
{
    as_t a;
    memset(&a, 0, sizeof a);

    buf_t inst = buf_new(sizeof(VkAccelerationStructureInstanceKHR),
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkAccelerationStructureInstanceKHR *in = inst.map;
    memset(in, 0, sizeof *in);
    in->transform.matrix[0][0] = 1.0f;
    in->transform.matrix[1][1] = 1.0f;
    in->transform.matrix[2][2] = 1.0f;
    in->instanceCustomIndex = 0;
    in->mask = 0xFF;
    in->instanceShaderBindingTableRecordOffset = 0;
    in->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    in->accelerationStructureReference = blas_addr;

    VkAccelerationStructureGeometryKHR geo = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.instances = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
            .arrayOfPointers = VK_FALSE,
            .data.deviceAddress = buffer_address(inst.buf),
        },
    };
    uint32_t prim_count = 1;
    VkAccelerationStructureBuildGeometryInfoKHR bi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = &geo,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    p_as_sizes(g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &prim_count, &sizes);
    printf("tlas: size %llu scratch %llu\n", (unsigned long long)sizes.accelerationStructureSize,
           (unsigned long long)sizes.buildScratchSize);

    a.storage = buf_new(sizes.accelerationStructureSize,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkAccelerationStructureCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = a.storage.buf,
        .offset = 0,
        .size = sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    };
    CHECK(p_create_as(g_dev, &ci, NULL, &a.as));

    VkPhysicalDeviceAccelerationStructurePropertiesKHR asp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &asp,
    };
    vkGetPhysicalDeviceProperties2(g_pd, &p2);
    VkDeviceAddress scratch = aligned_scratch(&a, sizes.buildScratchSize, &asp);

    VkAccelerationStructureBuildGeometryInfoKHR build = bi;
    build.dstAccelerationStructure = a.as;
    build.scratchData.deviceAddress = scratch;
    one_time_submit(record_tlas, &build);

    VkAccelerationStructureDeviceAddressInfoKHR ai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = a.as,
    };
    a.addr = p_get_as_addr(g_dev, &ai);
    printf("tlas: device address 0x%llx\n", (unsigned long long)a.addr);
    vkDestroyBuffer(g_dev, inst.buf, NULL);
    vkFreeMemory(g_dev, inst.mem, NULL);
    return a;
}

/* ------------------------------------------------------------------ setup */

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name))
            return 1;
    return 0;
}

static void require_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    if (!has_ext(e, n, name)) {
        fprintf(stderr, "gate: the live RADV device does not expose %s\n", name);
        exit(1);
    }
}

static PFN_vkVoidFunction load(const char *name)
{
    PFN_vkVoidFunction f = vkGetDeviceProcAddr(g_dev, name);
    if (!f) {
        fprintf(stderr, "gate: vkGetDeviceProcAddr(%s) returned NULL (device %s)\n",
                name, g_pd ? "created" : "not created");
        exit(1);
    }
    return f;
}

static void setup(void)
{
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "rtprobe",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    CHECK(vkCreateInstance(&ici, NULL, &g_inst));

    uint32_t n = 0;
    CHECK(vkEnumeratePhysicalDevices(g_inst, &n, NULL));
    if (!n) {
        fprintf(stderr, "gate: no Vulkan physical device\n");
        exit(1);
    }
    VkPhysicalDevice pds[4];
    if (n > 4)
        n = 4;
    CHECK(vkEnumeratePhysicalDevices(g_inst, &n, pds));
    g_pd = pds[0];

    VkPhysicalDeviceDriverProperties drv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &drv,
    };
    vkGetPhysicalDeviceProperties2(g_pd, &p2);
    printf("device: %s  api %u.%u.%u  driver %s %s\n", p2.properties.deviceName,
           VK_API_VERSION_MAJOR(p2.properties.apiVersion),
           VK_API_VERSION_MINOR(p2.properties.apiVersion),
           VK_API_VERSION_PATCH(p2.properties.apiVersion), drv.driverName, drv.driverInfo);

    uint32_t ec = 0;
    CHECK(vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ec, NULL));
    VkExtensionProperties *ex = malloc(ec * sizeof *ex);
    CHECK(vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ec, ex));
    require_ext(ex, ec, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    require_ext(ex, ec, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    require_ext(ex, ec, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    require_ext(ex, ec, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    free(ex);

    VkPhysicalDeviceRayQueryFeaturesKHR rq = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .pNext = &rq,
    };
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
        .pNext = &as,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &bda,
    };
    vkGetPhysicalDeviceFeatures2(g_pd, &f2);
    printf("features: accelerationStructure=%d rayQuery=%d bufferDeviceAddress=%d\n",
           as.accelerationStructure, rq.rayQuery, bda.bufferDeviceAddress);
    if (!as.accelerationStructure || !rq.rayQuery || !bda.bufferDeviceAddress) {
        fprintf(stderr, "gate: RADV exposes the extensions but not all RT features are enabled\n");
        exit(1);
    }

    const char *exts[] = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
    };
    float prio = 1.0f;
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &qn, NULL);
    VkQueueFamilyProperties *qf = malloc(qn * sizeof *qf);
    vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &qn, qf);
    uint32_t qfam = UINT32_MAX;
    for (uint32_t i = 0; i < qn; i++)
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qfam = i;
            break;
        }
    if (qfam == UINT32_MAX)
        for (uint32_t i = 0; i < qn; i++)
            if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                qfam = i;
                break;
            }
    free(qf);
    if (qfam == UINT32_MAX) {
        fprintf(stderr, "gate: no compute queue family\n");
        exit(1);
    }
    printf("queue family: %u\n", qfam);

    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qfam,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = sizeof exts / sizeof exts[0],
        .ppEnabledExtensionNames = exts,
    };
    CHECK(vkCreateDevice(g_pd, &dci, NULL, &g_dev));
    vkGetDeviceQueue(g_dev, qfam, 0, &g_queue);

    p_get_bda = (PFN_vkGetBufferDeviceAddressKHR)load("vkGetBufferDeviceAddressKHR");
    p_get_as_addr = (PFN_vkGetAccelerationStructureDeviceAddressKHR)load("vkGetAccelerationStructureDeviceAddressKHR");
    p_create_as = (PFN_vkCreateAccelerationStructureKHR)load("vkCreateAccelerationStructureKHR");
    p_destroy_as = (PFN_vkDestroyAccelerationStructureKHR)load("vkDestroyAccelerationStructureKHR");
    p_as_sizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)load("vkGetAccelerationStructureBuildSizesKHR");
    p_cmd_build_as = (PFN_vkCmdBuildAccelerationStructuresKHR)load("vkCmdBuildAccelerationStructuresKHR");

    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = qfam,
    };
    CHECK(vkCreateCommandPool(g_dev, &cpi, NULL, &g_pool));
}

/* --------------------------------------------------------------- dispatch */

static int run_probe(uint32_t n, VkAccelerationStructureKHR tlas, buf_t *out)
{
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = rayquery_spv_len,
        .pCode = rayquery_spv,
    };
    VkShaderModule sm;
    CHECK(vkCreateShaderModule(g_dev, &smci, NULL, &sm));

    VkDescriptorSetLayoutBinding binds[2] = {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = binds,
    };
    VkDescriptorSetLayout dsl;
    CHECK(vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = 2 * sizeof(uint32_t),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));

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
    CHECK(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));

    VkDescriptorPoolSize ps[2] = {
        {.type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .descriptorCount = 1},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1},
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 2,
        .pPoolSizes = ps,
    };
    VkDescriptorPool dp;
    CHECK(vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));

    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(g_dev, &dsai, &set));

    VkWriteDescriptorSetAccelerationStructureKHR asw = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &tlas,
    };
    VkDescriptorBufferInfo dbi = {.buffer = out->buf, .offset = 0, .range = VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &asw,
            .dstSet = set,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi,
        },
    };
    vkUpdateDescriptorSets(g_dev, 2, writes, 0, NULL);

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(g_dev, &cbai, &cb));
    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK(vkBeginCommandBuffer(cb, &cbbi));
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    uint32_t pc[2] = {n, n};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    uint32_t groups = (n + 7) / 8;
    vkCmdDispatch(cb, groups, groups, 1);
    CHECK(vkEndCommandBuffer(cb));

    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(g_dev, &fci, NULL, &fence));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    CHECK(vkQueueSubmit(g_queue, 1, &si, fence));
    VkResult wr = vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 30000000000ull);
    if (wr != VK_SUCCESS) {
        fprintf(stderr, "ray-query dispatch did not complete: %d\n", (int)wr);
        return -1;
    }
    printf("dispatch: %ux%u rays (%u groups) completed\n", n, n, groups);

    vkDestroyFence(g_dev, fence, NULL);
    vkFreeCommandBuffers(g_dev, g_pool, 1, &cb);
    vkDestroyDescriptorPool(g_dev, dp, NULL);
    vkDestroyPipeline(g_dev, pipe, NULL);
    vkDestroyPipelineLayout(g_dev, pl, NULL);
    vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    vkDestroyShaderModule(g_dev, sm, NULL);
    return 0;
}

/* --------------------------------------------------------------- verify */

int main(int argc, char **argv)
{
    uint32_t n = 128;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc)
            n = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: rtprobe [--size N]   (N x N rays, default 128)\n");
            return 0;
        }
    }
    if (n < 8 || n > 4096 || (n & (n - 1))) {
        fprintf(stderr, "--size must be a power of two in [8, 4096]\n");
        return 2;
    }

    const char *pt = getenv("RADV_PERFTEST");
    const char *allow = getenv("RTPROBE_ALLOW_UNPINNED");
    if ((!pt || !strstr(pt, RTPROBE_WAVE_PIN)) && !(allow && *allow == '1')) {
        fprintf(stderr,
                "refusing to run: RADV_PERFTEST must contain " RTPROBE_WAVE_PIN " "
                "(set RTPROBE_ALLOW_UNPINNED=1 only for a deliberate experiment)\n");
        return 2;
    }
    printf("rtprobe: %ux%u rays, RADV_PERFTEST=%s\n", n, n, pt ? pt : "(unset)");

    setup();

    as_t blas = build_blas();
    as_t tlas = build_tlas(blas.addr);

    buf_t results = buf_new((VkDeviceSize)n * n * 4 * sizeof(float),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    memset(results.map, 0xFF, (size_t)results.size);

    if (run_probe(n, tlas.as, &results)) {
        fprintf(stderr, "probe failed before verification\n");
        return 1;
    }

    const float *px = results.map;
    uint64_t expect_hits = 0, gpu_hits = 0, miss_mismatch = 0, bary_bad = 0, t_bad = 0;
    double max_bary_err = 0.0, max_t_err = 0.0;
    for (uint32_t y = 0; y < n; y++)
        for (uint32_t x = 0; x < n; x++) {
            float fx = ((float)x + 0.5f) / (float)n;
            float fy = ((float)y + 0.5f) / (float)n;
            float o[3] = {fx * 2.0f - 1.0f, fy * 2.0f - 1.0f, 1.0f};
            float d[3] = {0.0f, 0.0f, -1.0f};
            rtprobe_hit want = rtprobe_ray_triangle(o, d, k_v0, k_v1, k_v2, 0.001f, 100.0f);
            const float *q = px + ((size_t)y * n + x) * 4;
            int got = q[0] != 0.0f;
            expect_hits += (uint64_t)want.hit;
            gpu_hits += (uint64_t)got;
            if (want.hit != got) {
                if (miss_mismatch < 5)
                    fprintf(stderr, "mismatch at (%u,%u): analytic hit=%d gpu hit=%d\n", x, y, want.hit, got);
                miss_mismatch++;
                continue;
            }
            if (!got)
                continue;
            double eu = fabs((double)q[1] - (double)want.u);
            double ev = fabs((double)q[2] - (double)want.v);
            double et = fabs((double)q[3] - (double)want.t);
            if (eu > max_bary_err)
                max_bary_err = eu;
            if (ev > max_bary_err)
                max_bary_err = ev;
            if (et > max_t_err)
                max_t_err = et;
            if (eu > 1e-4 || ev > 1e-4)
                bary_bad++;
            if (et > 1e-4)
                t_bad++;
        }

    printf("pixels: %u  analytic hits: %llu  gpu hits: %llu\n", n * n,
           (unsigned long long)expect_hits, (unsigned long long)gpu_hits);
    printf("hit/miss mismatches: %llu  barycentric bad: %llu  t bad: %llu\n",
           (unsigned long long)miss_mismatch, (unsigned long long)bary_bad, (unsigned long long)t_bad);
    printf("max barycentric error: %.3e  max t error: %.3e\n", max_bary_err, max_t_err);
    printf("RESULT: %s\n", (miss_mismatch == 0 && bary_bad == 0 && t_bad == 0 && expect_hits > 0)
                                ? "PASS (100% exact hit/miss, barycentrics within 1e-4)"
                                : "FAIL");

    buf_free(&results);
    p_destroy_as(g_dev, tlas.as, NULL);
    buf_free(&tlas.storage);
    buf_free(&tlas.scratch);
    p_destroy_as(g_dev, blas.as, NULL);
    buf_free(&blas.storage);
    buf_free(&blas.scratch);
    vkDestroyCommandPool(g_dev, g_pool, NULL);
    vkDestroyDevice(g_dev, NULL);
    vkDestroyInstance(g_inst, NULL);
    return (miss_mismatch == 0 && bary_bad == 0 && t_bad == 0 && expect_hits > 0) ? 0 : 1;
}