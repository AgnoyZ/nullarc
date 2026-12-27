/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <math.h>
#include <sched.h>
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
#include "nvmtl_tess_synth.h"
#include "nvmtl_tess_draw.h"
#include "nvmtl_cache_version.h"
#include "nvmtl_cache_rec.h"
#include "nvmtl_tex_upload.h"
#include "nvmtl_upload_ring.h"
#include "nvmtl_cmd_refusal.h"
#include "nvmtl_completion.h"
#include "nvmtl_wave_size.h"
#include "nvmtl_sampler_state.h"
#include "nvmtl_spirv_desc.h"
#include "nvmtl_srgb_storage_compat.h"
#include "nvmtl_rt_desc.h"
#include "nvmtl_surf_share.h"   /* selector 23, opt-in: bind/arm only, never a pixel path */
#include "nvmtl_native_iosurface_vmidb.h"
#include "nvmtl_accel_wait.h"   /* pure NVAccel/NMXAccel surface-wait match, offline-testable */
#include "nvmtl_native_buf_coh.h" /* P0 zero-copy: Shared MTLBuffer VMID A/VMID B coherence state machine */
#include "nvmtl_g2_private_mirror.h" /* Item 275: A-authoritative Private G2 buffer mirror policy */
#include "nvmtl_g2_managed_mirror.h" /* Item 287: ordered Managed G2 VMID-B snapshot mirror policy */
#include "nvmtl_res2_guard.h"   /* Item 210: pure budget/eviction/timeout guard policy (offline-testable) */
#include "nvmtl_air_nir_loader.h" /* Stage 3 Phase 5: strict opt-in libnullarc_air_nir.dylib loader */
#include "nvmtl_native_render_g1_runtime.h" /* Item 166: opt-in G1a native render runtime + capture bridge */
#include "nvmtl_native_render_g2_runtime.h" /* Item 171: opt-in G2 3D render runtime + capture bridge */
#include "nvmtl_native_render_multipass.h" /* Wave 7C / P10-3b: multi-pass live commit bridge */
#include "nvmtl_native_present_iosurface.h" /* Wave 7C / P10-3b: native present fence-sync glue */
#include "nvmtl_ctx_resilience.h" /* Phase 2: compositor-aware recovery & native fallback policy */
static pthread_mutex_t g_resil_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_ctx_resilience_t g_resil;
static void nvmtl_resil_ensure_locked(void)
{
    if (!g_resil.initialized) nvmtl_ctx_resilience_init(&g_resil, getprogname());
}
static nvmtl_loss_action_t nvmtl_vk_handle_loss_locked(bool is_transient_reset)
{
    nvmtl_resil_ensure_locked();
    const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    return nvmtl_ctx_resilience_on_vk_failure(&g_resil, now_ns, is_transient_reset, false);
}
/* Item 265 P0: VK_ERROR_DEVICE_LOST (the kernel's WAITSEQ/SUBMIT answer kIOReturnAborted for a lost generation or a
 * latched deviceLost) is not a transient reset: latch the backend down for every role, WindowServer included, so
 * the compositor fails one command buffer cleanly instead of looping 6 x 25 s against dead hardware. */
static nvmtl_loss_action_t nvmtl_vk_handle_device_lost_locked(nvmtl_refusal reason)
{
    nvmtl_resil_ensure_locked();
    const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    return nvmtl_ctx_resilience_on_device_lost(&g_resil, now_ns, reason);
}
/* Item 265 P1: bounded, privacy-safe attribution for the first failing command buffer: process name + pid, last
 * bound pipeline kind/hash/shader count, and bound IOSurface IDs. Stack buffer only, no heap allocation. */
static void nvmtl_vk_log_cb_attrib(const char *stage, nvk_cmdbuf *c, int vk_result)
{
    nvmtl_hang_diag_info_t d;
    memset(&d, 0, sizeof d);
    d.queue_kind = (c && c->diag_pipe_kind == 2u) ? NVMTL_DIAG_QUEUE_COMPUTE : NVMTL_DIAG_QUEUE_GFX;
    d.vk_result = vk_result;
    d.refusal_reason = NVMTL_REFUSE_WITNESS_MISSING;
    d.pid = (int32_t)getpid();
    const char *pn = getprogname();
    if (pn) snprintf(d.proc_name, sizeof d.proc_name, "%s", pn);
    if (c) {
        d.pipe_kind = c->diag_pipe_kind;
        d.pipe_hash = c->diag_pipe_hash;
        d.shader_count = c->diag_shader_count;
        d.surface_count = c->diag_surface_n;
        for (unsigned i = 0; i < c->diag_surface_n && i < NVMTL_HANG_DIAG_SURF_MAX; i++) d.surface_ids[i] = c->diag_surfaces[i];
        d.draw_count = c->diag_draw_count;
        d.skipped_draws = c->skipped;
    }
    snprintf(d.last_draw_summary, sizeof d.last_draw_summary, "%s", stage ? stage : "submit");
    char line[512];
    (void)nvmtl_hang_diag_format(&d, line, sizeof line);
    nvlog("%s", line);
}
int nvmtl_vk_use_synthetic_error_cb(void)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    const bool use_synth = nvmtl_ctx_resilience_use_synthetic_error_cb(&g_resil);
    pthread_mutex_unlock(&g_resil_lock);
    return use_synth ? 1 : 0;
}
int nvmtl_vk_native_fallback_forced(void)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    const bool forced = g_resil.native_fallback_forced;
    pthread_mutex_unlock(&g_resil_lock);
    return forced ? 1 : 0;
}
int nvmtl_vk_note_native_transport_failure(void)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    const bool forced = nvmtl_ctx_resilience_note_native_failure(&g_resil, now_ns, false);
    pthread_mutex_unlock(&g_resil_lock);
    return forced ? 1 : 0;
}
/* Wave 16 W16-NM3 (Item 266): observability for the auto-demotion policy (native_transport_failures /
 * native_fallback_forced in the structured exit telemetry). */
void nvmtl_vk_native_resilience_stats(uint64_t *transport_failures, int *fallback_forced)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    if (transport_failures) *transport_failures = (uint64_t)g_resil.native_transport_fails;
    if (fallback_forced) *fallback_forced = g_resil.native_fallback_forced ? 1 : 0;
    pthread_mutex_unlock(&g_resil_lock);
}
static int g_sampler_anisotropy, g_sampler_mirror_clamp;
static int g_scalar_layout;

void nvlog(const char *fmt, ...);
static void nvmtl_cb_diag_pipe(nvk_cmdbuf *c, const nvk_pipeline *p, uint32_t kind, uint32_t shaders);   /* Item 265 P1 */

static __thread uint32_t g_copy_aspect_override, g_copy_bpp_override;
void nvmtl_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp) { g_copy_aspect_override = aspect; g_copy_bpp_override = bpp; }
static VkImageAspectFlags nvmtl_copy_aspect(const nvk_image *img)
{
    if (g_copy_aspect_override) return (VkImageAspectFlags)g_copy_aspect_override;
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
static VkImageAspectFlags nvmtl_barrier_aspect(const nvk_image *img)
{
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <pthread.h>
static pthread_mutex_t g_gpu_clock_lock = PTHREAD_MUTEX_INITIALIZER;
#if !(defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE)
static inline const char *nvmtl_pick_vk(const char *staged, const char *dev) {
    return access(staged, R_OK) == 0 ? staged : dev;
}
#define NVMTL_LOADER nvmtl_pick_vk("/Library/GPUBundles/nvmtl/libvulkan.dylib", \
                                   "/Library/GPUBundles/nvmtl/libvulkan.dylib")
#endif
/*
 * The Vulkan driver under this process's Metal device follows the GPU it runs on: NVK for NVIDIA (the NVAccel
 * accelerator), RADV for AMD and ANV for Intel (NMXAccel, the accelerator for the GPUs NMXGPU drives).
 */
#include <IOKit/IOKitLib.h>
static uint16_t g_vendor, g_pci_device;
static uint32_t g_device_id;   /* Vulkan device id, what nvmtl_phoenix_color_gtt() keys on */
static uint64_t g_accelerator_id;
static pthread_mutex_t g_accelerator_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t nvmtl_pci_id_of(io_service_t accel, CFStringRef key)
{
    io_registry_entry_t pci = 0; uint16_t v = 0;
    if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) != KERN_SUCCESS) return 0;
    CFTypeRef d = IORegistryEntryCreateCFProperty(pci, key, kCFAllocatorDefault, 0);
    if (d && CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)d) >= 2) {
        const UInt8 *b = CFDataGetBytePtr((CFDataRef)d); v = (uint16_t)(b[0] | (b[1] << 8));
    }
    if (d) CFRelease(d);
    IOObjectRelease(pci);
    return v;
}
/* One Vulkan device per process: accept only the same registry accelerator after the first choice. */
uint16_t nvmtl_vk_set_accelerator(mach_port_t accel)
{
    uint64_t identity = 0;
    if (!accel || IORegistryEntryGetRegistryEntryID(accel, &identity) != KERN_SUCCESS || !identity) return 0;
    uint16_t v = nvmtl_pci_id_of(accel, CFSTR("vendor-id"));
    uint16_t device = nvmtl_pci_id_of(accel, CFSTR("device-id"));
    if (!device || !((IOObjectConformsTo(accel, "NMXAccel") && (v == 0x1002 || v == 0x8086)) ||
                     (IOObjectConformsTo(accel, "NVAccel") && v == 0x10de))) return 0;
    pthread_mutex_lock(&g_accelerator_lock);
    if (!g_vendor) { g_vendor = v; g_pci_device = device; g_accelerator_id = identity; }
    uint16_t accepted = g_accelerator_id == identity && g_vendor == v && g_pci_device == device ? v : 0;
    pthread_mutex_unlock(&g_accelerator_lock);
    return accepted;
}
/* Nullarc's AMD accelerator takes precedence when Vulkan is requested before a Metal device. */
uint16_t nvmtl_vk_vendor(void)
{
    pthread_mutex_lock(&g_accelerator_lock);
    uint16_t selected = g_vendor;
    pthread_mutex_unlock(&g_accelerator_lock);
    if (selected) return selected;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    uint16_t v = s ? nvmtl_vk_set_accelerator(s) : 0;
    if (s) IOObjectRelease(s);
    if (v) return v;
    s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    v = s ? nvmtl_vk_set_accelerator(s) : 0;
    if (s) IOObjectRelease(s);
    return v;
}
#if !(defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE)
static const char *nvmtl_vk_icd_json(void) {
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/radeon_icd.json";
    case 0x8086: return "/Library/GPUBundles/nvmtl/intel_icd.json";
    default:     return "/Library/GPUBundles/nvmtl/nvk_icd.json";
    }
}
#define NVMTL_ICD    nvmtl_vk_icd_json()
static inline const char *nvmtl_icd_lib_path(void) {
    const char *e = getenv("NVMTL_ICD_LIB"); if (e && access(e, R_OK) == 0) return e;
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib";
    case 0x8086: return "/Library/GPUBundles/nvmtl/libvulkan_intel.dylib";
    default:     return "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib";
    }
}
#define NVMTL_ICD_LIB nvmtl_icd_lib_path()
#endif

static void *g_lib;
static int g_sample_loader_unwrapped;
static VkInstance g_inst; static VkPhysicalDevice g_pdev; static VkDevice g_dev; static VkQueue g_queue;
/* Persistent VkPipelineCache: created after the device, passed to every
 * pipeline compile, flushed to disk when new pipelines arrive (debounced). */
static VkPipelineCache g_vk_pipe_cache;
static void nvmtl_pipe_cache_note_pipeline(void);
static int g_host_query_reset, g_occlusion_precise;
static int g_atomic64_buffer, g_atomic64_shared;
static int g_coop_matrix, g_float16, g_vulkan_memory_model, g_vulkan_memory_device_scope, g_storage16, g_uniform_storage16;
static int g_bindless;
/* compute wave size (subgroup size) pinning: NVMTL_COMPUTE_WAVE_SIZE=auto|32|64, see nvmtl_wave_size.h */
static nvmtl_wave g_wave;
/* Stage 0 compute backend routing (docs/NATIVE-COMPUTE-BACKEND.md). Resolved once, lazily, on the first compute
 * dispatch. With NVMTL_COMPUTE_BACKEND unset the answer is radv and nothing below this comment changes behaviour:
 * the native ops are not implemented in Stage 0, so nvmtl_native_ready stays 0 and every dispatch takes the
 * existing path. */
static int g_compute_backend_resolved;
static nvmtl_backend g_compute_backend = NVMTL_BACKEND_RADV;
static nvmtl_compute_backend_stats g_compute_backend_stats;
/* Stage 2B: the per-command-buffer native record. One command buffer is recorded at a time per thread (the Metal
 * layer never records two command buffers concurrently on one thread), so a thread-local record is enough and needs
 * no lock. It is opened lazily on the first compute dispatch of a command buffer, only when the process resolved to
 * native, and it is consulted once, at submit. */
static _Thread_local nvmtl_native_cb tls_native_cb;
static _Thread_local int tls_native_cb_open;
static VkPhysicalDeviceMemoryProperties g_memp;
static uint32_t g_qfam = UINT32_MAX;
static uint32_t g_timestamp_bits;
static PFN_vkGetCalibratedTimestampsEXT pvkGetCalibratedTimestampsEXT;
static nvmtl_gpu_clock g_gpu_clock;
static char g_name[256];
static VkPhysicalDeviceLimits g_lim;
static int g_feat_bc, g_feat_multiview;   /* textureCompressionBC / Vulkan11 multiview */
static uint32_t g_sm_count;
static _Atomic int g_state;
static _Atomic long g_slow_submit_ms;
static _Atomic uint64_t g_submit_wait_ns, g_submit_waits;
void nvmtl_vk_submit_wait_stats(uint64_t *total_ns, uint64_t *waits)
{
    if (total_ns) *total_ns = atomic_load(&g_submit_wait_ns);
    if (waits) *waits = atomic_load(&g_submit_waits);
}
static long nvmtl_gpu_wait_budget_ms(void)
{
    static long cached;
    if (cached) return cached;
    const char *e = getenv("NVRM_FLUSH_TIMEOUT_MS");
    long v = e ? atol(e) : 0;
    if (v > 0) { cached = v; return cached; }
    const char *me = getprogname();
    cached = (me && strcmp(me, "WindowServer") == 0) ? 5000 : 60000;
    return cached;
}
static size_t g_alloc_bytes;
static uint64_t g_buf_made, g_buf_gone, g_img_made, g_img_gone;
static uint64_t g_pool_blocks, g_pool_live, g_pool_bytes;
static uint64_t g_img_align, g_sys_align;
void (*nvmtl_purge_report_hook)(const char *why);
static uint64_t g_budget_delta;
static int g_budget_stale;
static void nvmtl_vk_budget_charge(uint64_t bytes)
{
    g_budget_delta += (bytes + 65535ull) & ~65535ull;
}
static uint64_t g_vram_bytes, g_sys_bytes, g_spilled;
static int g_budget_ext;
static int g_rt;
static int g_rt_desc;   /* AS descriptors active: mutable buffer band accepted by the device */
static PFN_vkGetDescriptorSetLayoutSupport pvkGetDescriptorSetLayoutSupport;
#define NVMTL_RT_BUFFER_USAGE (g_rt ? (VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR) : 0)
static PFN_vkCreateAccelerationStructureKHR pvkCreateAccelerationStructureKHR;
static PFN_vkDestroyAccelerationStructureKHR pvkDestroyAccelerationStructureKHR;
static PFN_vkGetAccelerationStructureBuildSizesKHR pvkGetAccelerationStructureBuildSizesKHR;
static PFN_vkCmdBuildAccelerationStructuresKHR pvkCmdBuildAccelerationStructuresKHR;
static PFN_vkGetAccelerationStructureDeviceAddressKHR pvkGetAccelerationStructureDeviceAddressKHR;
static PFN_vkCmdCopyAccelerationStructureKHR pvkCmdCopyAccelerationStructureKHR;
#define NVMTL_VRAM_NONIMAGE (2655ull << 20)
#define NVMTL_VRAM_HEADROOM_DEFAULT (1024ull << 20)
static uint64_t nvmtl_vk_headroom(void)
{
    static long long ovr = -2;
    if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_HEADROOM_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    return ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_HEADROOM_DEFAULT;
}
#define NVMTL_VRAM_HEADROOM nvmtl_vk_headroom()
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);

static uint64_t g_buf_vram_refused;
static uint64_t g_heap_vram_refused;
static uint64_t g_cmd_begun, g_cmd_submitted, g_cmd_abandoned;
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned)
{
    if (begun) *begun = g_cmd_begun; if (submitted) *submitted = g_cmd_submitted; if (abandoned) *abandoned = g_cmd_abandoned;
}
void nvmtl_vk_counts(uint64_t *bm, uint64_t *bg, uint64_t *im, uint64_t *ig, size_t *bytes)
{
    if (bm) *bm = g_buf_made;  if (bg) *bg = g_buf_gone;
    if (im) *im = g_img_made;  if (ig) *ig = g_img_gone;
    if (bytes) *bytes = g_alloc_bytes;
}

#define INSTANCE_FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures) \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceMemoryProperties2) X(vkGetPhysicalDeviceProperties2) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DEVICE_FNS(X) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) \
    X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkDestroyPipeline) X(vkDestroyRenderPass) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdPushConstants) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdBindPipeline) X(vkCmdDraw) X(vkCmdEndRenderPass) X(vkEndCommandBuffer) \
    X(vkQueueSubmit) X(vkQueueBindSparse) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkDestroyFence) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkDeviceWaitIdle) X(vkFreeCommandBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetPrimitiveTopology) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdBindVertexBuffers) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCreateSampler) X(vkDestroySampler) X(vkFreeDescriptorSets) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdFillBuffer) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkGetBufferDeviceAddress) X(vkCmdWriteTimestamp) X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdCopyQueryPoolResults) X(vkGetQueryPoolResults) X(vkDestroyQueryPool) X(vkResetQueryPool) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatchIndirect) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyFramebuffer) X(vkDestroyCommandPool) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetDepthBiasEnable)
static int g_dyn3;
static int g_provoking;   /* provoking vertex is per-draw dynamic state, and the last vertex can provoke */
static int g_divisor;     /* per-instance step rates (VK_KHR_vertex_attribute_divisor), up to g_max_divisor */
static uint32_t g_max_divisor;
static PFN_vkCmdSetProvokingVertexModeEXT pvkCmdSetProvokingVertexModeEXT;
static int g_tess;
static int g_indep;
static int g_a2one;
static int g_dual;
static int g_wide;
static PFN_vkCmdSetLineWidth pvkCmdSetLineWidth;
static int g_pstat;
static PFN_vkGetPipelineExecutablePropertiesKHR p_pstat_props;
static PFN_vkGetPipelineExecutableStatisticsKHR p_pstat_stats;
static int g_mutable;
static int g_mutable_layout, g_mutable_stex, g_mutable_buf;
static PFN_vkCreateBufferView pvkCreateBufferView; static PFN_vkDestroyBufferView pvkDestroyBufferView;
static void *g_dummyTexAlias, *g_dummyTexView;
static void nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4]);
static int g_host_import; static size_t g_host_align;
static int g_linmod;
static PFN_vkGetMemoryHostPointerPropertiesEXT pvkGetMemoryHostPointerPropertiesEXT;
static int g_sample_locations;
#include "nvmtl_sample_depth_contract.h"
static VkResult (*pnvk_sample_depth_contract)(VkDevice, uint32_t *, uint32_t *);
static VkResult (*pnvk_sample_depth_image)(VkDevice, VkImage, uint32_t *);
static uint32_t g_sample_depth_flags, g_sample_depth_counts;
static VkPhysicalDeviceSampleLocationsPropertiesEXT g_sample_props;
static PFN_vkCmdSetSampleLocationsEXT pvkCmdSetSampleLocationsEXT;
static int g_clip;
static int g_topo_any;
static PFN_vkCmdSetPolygonModeEXT pvkCmdSetPolygonModeEXT;
static PFN_vkCmdSetDepthClipEnableEXT pvkCmdSetDepthClipEnableEXT;
static PFN_vkCmdBindVertexBuffers2 pvkCmdBindVertexBuffers2;
static PFN_vkCreateRenderPass2 pvkCreateRenderPass2;
static uint32_t g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none;
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode);
#define DECL(f) static PFN_##f p##f;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr; static PFN_vkCreateInstance pvkCreateInstance;
// Chrome's GPU process (and other sandboxed renderers) may not read sysctl hw.memsize, so the driver's
// sysconf(_SC_PHYS_PAGES) returns -1 there; NVK then fails "Failed to query total system memory", the device never comes
// up and the app has no Metal device (measured 10-12: Chrome on an RTX 5060 had no WebGL with its GPU sandbox on, and
// WebGL on the GPU with it off). The kernel's host_info answers the same number through a Mach call sandboxes allow.
#include "nvmtl_fd_token.h"
static long nvmtl_sysconf(int name)
{
    long v = sysconf(name);
    if (v > 0 || name != _SC_PHYS_PAGES) return v;
    static mach_port_t host;
    if (!host) host = mach_host_self();
    host_basic_info_data_t hi; mach_msg_type_number_t n = HOST_BASIC_INFO_COUNT;
    if (host_info(host, HOST_BASIC_INFO, (host_info_t)&hi, &n) != KERN_SUCCESS || !hi.max_mem) return v;
    long page = getpagesize();
    return page > 0 ? (long)(hi.max_mem / (uint64_t)page) : v;
}
// WindowServer runs with real uid root and effective uid _windowserver. Mesa takes that for a setuid program and turns
// its shader disk cache off (__normal_user()), so every boot compiled every WindowServer pipeline again; on battery in
// Low Power Mode one compile held the main thread past the 40 s watchdog (10-22). The driver's getuid/getgid answer
// the effective ids, which own the cache directory.
static uid_t nvmtl_icd_getuid(void) { return geteuid(); }
static gid_t nvmtl_icd_getgid(void) { return getegid(); }
// Point one imported symbol of the image that holds `inside` at `repl` (its lazy and non-lazy pointers). Returns how
// many pointers were changed. The driver's own dylib only: nothing else in the process is touched.
static int nvmtl_rebind_import(const void *inside, const char *symbol, void *repl)
{
    Dl_info di;
    if (!dladdr(inside, &di) || !di.dli_fbase) return -1;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) return -1;
    const struct segment_command_64 *text = NULL, *linkedit = NULL;
    const struct symtab_command *st = NULL; const struct dysymtab_command *dst = NULL;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)c;
            if (!strcmp(sg->segname, SEG_TEXT)) text = sg;
            else if (!strcmp(sg->segname, SEG_LINKEDIT)) linkedit = sg;
        } else if (c->cmd == LC_SYMTAB) st = (const struct symtab_command *)c;
        else if (c->cmd == LC_DYSYMTAB) dst = (const struct dysymtab_command *)c;
    }
    if (!text || !linkedit || !st || !dst || !dst->nindirectsyms) return -1;
    const intptr_t slide = (intptr_t)mh - (intptr_t)text->vmaddr;
    const uint8_t *lebase = (const uint8_t *)(slide + linkedit->vmaddr - linkedit->fileoff);
    const struct nlist_64 *syms = (const struct nlist_64 *)(lebase + st->symoff);
    const char *strs = (const char *)(lebase + st->stroff);
    const uint32_t *ind = (const uint32_t *)(lebase + dst->indirectsymoff);
    int changed = 0;
    lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const struct segment_command_64 *)c;
        if (strncmp(sg->segname, "__DATA", 6)) continue;
        const struct section_64 *sec = (const struct section_64 *)(sg + 1);
        for (uint32_t k = 0; k < sg->nsects; k++, sec++) {
            const uint32_t type = sec->flags & SECTION_TYPE;
            if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
            void **slots = (void **)(slide + sec->addr);
            for (uint64_t e = 0; e < sec->size / sizeof(void *); e++) {
                if ((uint64_t)sec->reserved1 + e >= dst->nindirectsyms) break;   // a malformed table ends the section
                const uint32_t si = ind[sec->reserved1 + e];
                if (si == INDIRECT_SYMBOL_ABS || si == INDIRECT_SYMBOL_LOCAL || (si & INDIRECT_SYMBOL_ABS) || si >= st->nsyms) continue;
                if (syms[si].n_un.n_strx >= st->strsize) continue;
                if (strcmp(strs + syms[si].n_un.n_strx, symbol)) continue;
                vm_address_t page = (vm_address_t)&slots[e] & ~(vm_address_t)(getpagesize() - 1);
                // __DATA_CONST is read-only after binding: open the one page, write, close it again
                if (vm_protect(mach_task_self(), page, getpagesize(), 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) continue;
                slots[e] = repl;
                if (!strcmp(sg->segname, "__DATA_CONST")) vm_protect(mach_task_self(), page, getpagesize(), 0, VM_PROT_READ);
                changed++;
            }
        }
    }
    return changed;
}

INSTANCE_FNS(DECL) DEVICE_FNS(DECL)
#undef DECL
#define LOAD_I(f) do { p##f = (PFN_##f)pvkGetInstanceProcAddr(g_inst, #f); if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);
#define LOAD_D(f) do { p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);   if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);

_Static_assert(sizeof(VkBuffer) == sizeof(void *) && _Alignof(VkBuffer) == _Alignof(void *), "VkBuffer bridge ABI");
static VkResult nvmtl_opaque_CreateBuffer(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateBuffer(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkDeviceMemory) == sizeof(void *) && _Alignof(VkDeviceMemory) == _Alignof(void *), "VkDeviceMemory bridge ABI");
static VkResult nvmtl_opaque_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkDeviceMemory handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateMemory(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImage) == sizeof(void *) && _Alignof(VkImage) == _Alignof(void *), "VkImage bridge ABI");
static VkImageCreateFlags nvmtl_sample_depth_flags(const VkImageCreateInfo *info)
{
    if (!g_sample_locations || info->samples <= VK_SAMPLE_COUNT_1_BIT || info->tiling != VK_IMAGE_TILING_OPTIMAL ||
        !(info->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return info->flags;
    switch (info->format) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return info->flags | VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    default: return info->flags;
    }
}
static int nvmtl_fbfetch_on(void);
static VkResult nvmtl_typed_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, VkImage *out)
{
    if (!info || !out) return VK_ERROR_UNKNOWN;
    VkImageCreateInfo adjusted = *info;
    adjusted.flags = nvmtl_sample_depth_flags(info);
    // a colour attachment is also an input attachment for [[color(n)]] framebuffer fetch (nvmtl_fbfetch_on)
    if ((adjusted.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on()) adjusted.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImage(dev, &adjusted, allocator, &handle);
    if (result != VK_SUCCESS) return result;
    if (g_sample_locations &&
        (adjusted.flags & VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT)) {
        uint32_t flags = 0;
        result = pnvk_sample_depth_image ? pnvk_sample_depth_image(dev, handle, &flags) : VK_ERROR_FEATURE_NOT_PRESENT;
        if (result != VK_SUCCESS || (flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) {
            pvkDestroyImage(dev, handle, allocator);
            return result != VK_SUCCESS ? result : VK_ERROR_FEATURE_NOT_PRESENT;
        }
    }
    *out = handle;
    return VK_SUCCESS;
}
static VkResult nvmtl_opaque_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = nvmtl_typed_CreateImage(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImageView) == sizeof(void *) && _Alignof(VkImageView) == _Alignof(void *), "VkImageView bridge ABI");
static VkResult nvmtl_opaque_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImageView handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImageView(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkPipelineLayout) == sizeof(void *) && _Alignof(VkPipelineLayout) == _Alignof(void *), "VkPipelineLayout bridge ABI");
static VkResult nvmtl_opaque_CreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkPipelineLayout handle = VK_NULL_HANDLE;
    VkResult result = pvkCreatePipelineLayout(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkCommandPool) == sizeof(void *) && _Alignof(VkCommandPool) == _Alignof(void *), "VkCommandPool bridge ABI");
static VkResult nvmtl_opaque_CreateCommandPool(VkDevice dev, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkCommandPool handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateCommandPool(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
static VkResult nvmtl_opaque_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo pinfo;
    if (g_pstat) { pinfo = *info; pinfo.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; info = &pinfo; }
    VkResult result = pvkCreateGraphicsPipelines(dev, cache, count, info, allocator, &handle);
    if (result == VK_SUCCESS) { *out = handle; nvmtl_pipe_cache_note_pipeline(); }
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
int nvmtl_vk_pipeline_stats(void *pipe, char *out, size_t n)
{
    if (!n) return -1; out[0] = 0;
    if (!g_pstat || !pipe || !p_pstat_props || !p_pstat_stats) return -1;
    VkPipelineInfoKHR pi = { VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, (VkPipeline)pipe };
    uint32_t ne = 0; if (p_pstat_props(g_dev, &pi, &ne, NULL) != VK_SUCCESS || !ne) return -1;
    VkPipelineExecutablePropertiesKHR ep[4]; if (ne > 4) ne = 4;
    for (uint32_t i = 0; i < ne; i++) ep[i] = (VkPipelineExecutablePropertiesKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
    if (p_pstat_props(g_dev, &pi, &ne, ep) < 0) return -1;
    static const char *lname[] = { "Instruction count", "Static cycle count", "Max warps/SM", "Number of GPRs", "Spills to memory",
                                   "Fills from memory", "Spills to reg", "Fills from reg", "Code size", "SLM size" };
    static const char *sname[] = { "instr", "cyc", "warps", "gpr", "spillM", "fillM", "spillR", "fillR", "code", "slm" };
    size_t w = 0;
    for (uint32_t e = 0; e < ne && w + 1 < n; e++) {
        int k = snprintf(out + w, n - w, "%s%s:", e ? " | " : "", ep[e].name); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        VkPipelineExecutableInfoKHR ei = { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, (VkPipeline)pipe, e };
        VkPipelineExecutableStatisticKHR st[16]; uint32_t ns = 16;
        for (uint32_t i = 0; i < ns; i++) st[i] = (VkPipelineExecutableStatisticKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
        if (p_pstat_stats(g_dev, &ei, &ns, st) < 0) continue;
        for (uint32_t i = 0; i < ns && w + 1 < n; i++) {
            const char *nm = st[i].name; for (unsigned j = 0; j < sizeof lname / sizeof *lname; j++) if (!strcmp(nm, lname[j])) { nm = sname[j]; break; }
            unsigned long long v = st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR ? (unsigned long long)st[i].value.i64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? (unsigned long long)st[i].value.f64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR ? (unsigned long long)st[i].value.b32 : st[i].value.u64;
            k = snprintf(out + w, n - w, " %s %llu", nm, v); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        }
    }
    return 0;
}
static VkResult nvmtl_opaque_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateComputePipelines(dev, cache, count, info, allocator, &handle);
    if (result == VK_SUCCESS) { *out = handle; nvmtl_pipe_cache_note_pipeline(); }
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
_Static_assert(sizeof(VkPipeline) == sizeof(void *) && _Alignof(VkPipeline) == _Alignof(void *), "VkPipeline bridge ABI");
_Static_assert(sizeof(VkCommandBuffer) == sizeof(void *) && _Alignof(VkCommandBuffer) == _Alignof(void *), "VkCommandBuffer bridge ABI");
static VkResult nvmtl_opaque_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *info, void **out)
{
    if (info->commandBufferCount != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkCommandBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateCommandBuffers(dev, info, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}

#define VKCK(x, what) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { nvlog("vk: %s -> %d", what, r_); return -1; } } while (0)
#include <fcntl.h>
typedef struct { uint32_t version, surfaceID, plane, pad; uint64_t size_B; } nvmtl_vram_rec;
static void (*pnvk_stage_import)(const nvmtl_vram_rec *);
static uint32_t (*pnvk_surface_dirty)(VkDevice, uint32_t, uint32_t);
static int (*pnvk_sparse)(void);
static int g_qsparse, g_sparse;
static int g_extfd;

int nvmtl_vk_format_block(uint32_t f, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes)
{
    if (f >= 131 && f <= 146) { *bw = *bh = 4; *block_bytes = (f <= 134 || f == 139 || f == 140) ? 8 : 16; return 1; }
    *bw = *bh = 1; *block_bytes = 0; return 0;
}
static inline uint32_t nvmtl_blocks(uint32_t v, uint32_t b) { return b > 1 ? (v + b - 1) / b : v; }

static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what);
static int nvmtl_spirv_ok(const void *p, size_t n, const char *what)
{
    if (!p || n < 20 || (n & 3u)) {
        nvlog("vk: %s is not SPIR-V (%zu bytes) — refusing to build a pipeline from it", what, n);
        return 0;
    }
    uint32_t magic = ((const uint32_t *)p)[0];
    if (magic != 0x07230203u) {
        nvlog("vk: %s is not SPIR-V (first word 0x%08x, %zu bytes) — refusing to build a pipeline from it",
              what, magic, n);
        return 0;
    }
    if (!(g_atomic64_buffer && g_atomic64_shared)) {
        const uint32_t *w = p;
        size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2 && w[i + 1] == 12) {
                nvlog("vk: %s requires integer atomic64 features unavailable on this device", what);
                return 0;
            }
            i += count;
        }
    }
    {
        const uint32_t *w = p; size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2) {
                uint32_t cap = w[i + 1];
                int supported = cap == 9 ? g_float16 : cap == 4433 ? g_storage16 : cap == 4434 ? g_uniform_storage16 :
                                cap == 5345 ? g_vulkan_memory_model : cap == 5346 ? g_vulkan_memory_device_scope :
                                cap == 6022 ? g_coop_matrix : 1;
                if (!supported) { nvlog("vk: %s requires unavailable enabled capability %u", what, cap); return 0; }
            }
            i += count;
        }
    }
    return nvmtl_spirv_bands_ok(p, n, what);
}

#define NVMTL_VKMSG_SITES    128
#define NVMTL_VKMSG_VERBATIM 8
#define NVMTL_VKMSG_EVERY    4096
static struct { uint64_t key, n; } g_vkmsg_sites[NVMTL_VKMSG_SITES];
static uint64_t g_vkmsg_over;
static int g_vkmsg_want;
static VkDebugUtilsMessengerEXT g_vkmsg;
static pthread_mutex_t g_vkmsg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t nvmtl_vkmsg_key(const char *id, const char *m)
{
    uint64_t h = 1469598103934665603ull; int dig = 0;
    for (const char *s = id; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    h ^= 0xff; h *= 1099511628211ull;
    for (const char *s = m; *s; s++) {
        int d = *s >= '0' && *s <= '9'; if (d && dig) continue; dig = d;
        h ^= d ? (unsigned char)'#' : (unsigned char)*s; h *= 1099511628211ull;
    }
    return h ? h : 1;
}
static int nvmtl_vkmsg_budget(uint64_t key, uint64_t *rep, int *full)
{
    *rep = 0; *full = 0; uint64_t n; int i = 0;
    pthread_mutex_lock(&g_vkmsg_lock);
    for (; i < NVMTL_VKMSG_SITES; i++) {
        if (g_vkmsg_sites[i].key == key) break;
        if (!g_vkmsg_sites[i].key) { g_vkmsg_sites[i].key = key; break; }
    }
    if (i < NVMTL_VKMSG_SITES) n = ++g_vkmsg_sites[i].n; else { n = ++g_vkmsg_over; *full = 1; }
    pthread_mutex_unlock(&g_vkmsg_lock);
    if (n <= NVMTL_VKMSG_VERBATIM) return 1;
    if (n % NVMTL_VKMSG_EVERY == 0) { *rep = n; return 1; }
    return 0;
}
static VkBool32 VKAPI_PTR nvmtl_vkmsg_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                         const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    (void)type; (void)user;
    const char *id = d && d->pMessageIdName ? d->pMessageIdName : "?", *m = d && d->pMessage ? d->pMessage : "(no message)";
    uint64_t rep; int full;
    if (!nvmtl_vkmsg_budget(nvmtl_vkmsg_key(id, m), &rep, &full)) return VK_FALSE;
    const char *b = strrchr(id, '/'); b = b ? b + 1 : id;
    char t[600]; snprintf(t, sizeof t, "nvk-reason: %s %s: %s", (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "E" : "W", b, m);
    for (char *c = t; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
    extern const char *nvmtl_log_path(void);
    FILE *f = fopen(nvmtl_log_path(), "a");
    if (f) {
        if (rep) fprintf(f, "pid %d NVMTL: %s   [logged %llu times now%s]\n", getpid(), t, (unsigned long long)rep, full ? ", table full" : "");
        else     fprintf(f, "pid %d NVMTL: %s%s\n", getpid(), t, full ? "   [table full]" : "");
        fclose(f);
    }
    return VK_FALSE;
}
static int nvmtl_vkmsg_off_by_env(void) { const char *e = getenv("NVMTL_NVK_MESSAGES"); return e && !strcmp(e, "0"); }
static int nvmtl_vkmsg_listed(void)
{
    if (nvmtl_vkmsg_off_by_env()) return 0;
    PFN_vkEnumerateInstanceExtensionProperties en =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0; if (!en || en(NULL, &n, NULL) != VK_SUCCESS || !n) return 0;
    VkExtensionProperties *p = calloc(n, sizeof *p); if (!p) return 0;
    int hit = 0; VkResult r = en(NULL, &n, p);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) hit = 1;
    free(p); return hit;
}

static int nvmtl_sample_loader_diagnostic(void)
{
    if (pnvk_sample_depth_contract || pnvk_sample_depth_image) return 0;
    const char *layers = getenv("VK_INSTANCE_LAYERS");
    if (!layers || strcmp(layers, "VK_LAYER_KHRONOS_validation") ||
        getenv("VK_LOADER_LAYERS_ENABLE") || getenv("VK_LOADER_LAYERS_ALLOW") ||
        getenv("VK_LOADER_LAYERS_DISABLE")) return 0;
    PFN_vkEnumerateInstanceLayerProperties enlayer =
        (PFN_vkEnumerateInstanceLayerProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
    PFN_vkEnumerateInstanceExtensionProperties enext =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0;
    if (!enlayer || !enext || enlayer(&n, NULL) != VK_SUCCESS || n != 1) return 0;
    VkLayerProperties layer;
    if (enlayer(&n, &layer) != VK_SUCCESS || n != 1 ||
        strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation")) return 0;
    n = 0;
    if (enext(layer.layerName, &n, NULL) != VK_SUCCESS || !n || n > 128) return 0;
    VkExtensionProperties *ext = calloc(n, sizeof *ext);
    if (!ext) return 0;
    int settings = 0, validation = 0;
    VkResult r = enext(layer.layerName, &n, ext);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; ++i) {
        settings |= !strcmp(ext[i].extensionName, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
        validation |= !strcmp(ext[i].extensionName, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
    }
    free(ext); return settings && validation;
}
static VkResult nvmtl_vkmsg_create_instance(VkInstanceCreateInfo *ici)
{
    VkInstanceCreateInfo original = *ici;
    const char *ext[16]; uint32_t count = original.enabledExtensionCount;
    if (count > 13) return pvkCreateInstance(ici, NULL, &g_inst);
    for (uint32_t i = 0; i < count; ++i) ext[i] = original.ppEnabledExtensionNames[i];
    g_vkmsg_want = nvmtl_vkmsg_listed();
    const uint32_t diagnostic_count = count;
    if (g_vkmsg_want) ext[count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    g_sample_loader_unwrapped = !original.enabledLayerCount && nvmtl_sample_loader_diagnostic();
    VkBool32 wrap = VK_FALSE;
    VkLayerSettingEXT setting = { "VK_LAYER_KHRONOS_validation", "unique_handles",
        VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &wrap };
    VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validation = { VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        original.pNext, 1, &sync, 0, NULL };
    VkLayerSettingsCreateInfoEXT settings = { VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT,
        &validation, 1, &setting };
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (g_sample_loader_unwrapped) {
        ext[count++] = VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
        ext[count++] = VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME;
        ici->pNext = &settings; ici->enabledLayerCount = 1; ici->ppEnabledLayerNames = &layer;
    }
    ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
    VkResult r = pvkCreateInstance(ici, NULL, &g_inst);
    if (r != VK_SUCCESS && g_vkmsg_want) {

        for (uint32_t i = diagnostic_count; i + 1 < count; ++i) ext[i] = ext[i + 1];
        --count; g_vkmsg_want = 0;
        ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
        r = pvkCreateInstance(ici, NULL, &g_inst);
    }
    if (r != VK_SUCCESS) g_sample_loader_unwrapped = 0;
    *ici = original;
    return r;
}
static void nvmtl_vkmsg_arm(void)
{
    if (!g_vkmsg_want) {
        nvlog("vk: NVK messages OFF: %s", nvmtl_vkmsg_off_by_env() ? "NVMTL_NVK_MESSAGES=0" : "the instance has no VK_EXT_debug_utils");
        return;
    }
    PFN_vkCreateDebugUtilsMessengerEXT c = (PFN_vkCreateDebugUtilsMessengerEXT)pvkGetInstanceProcAddr(g_inst, "vkCreateDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerCreateInfoEXT mi = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, NULL, 0,
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        nvmtl_vkmsg_cb, NULL };
    VkResult r = c ? c(g_inst, &mi, NULL, &g_vkmsg) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (r != VK_SUCCESS) { g_vkmsg = VK_NULL_HANDLE; nvlog("vk: NVK messages OFF: vkCreateDebugUtilsMessengerEXT %s %d", c ? "returned" : "is missing,", r); return; }
    nvlog("vk: NVK messages ON: its own warnings and errors land here as \"nvk-reason:\"");
    const char *e = getenv("NVMTL_NVK_MESSAGES");
    if (e && !strcmp(e, "probe")) {
        PFN_vkSubmitDebugUtilsMessageEXT s = (PFN_vkSubmitDebugUtilsMessageEXT)pvkGetInstanceProcAddr(g_inst, "vkSubmitDebugUtilsMessageEXT");
        VkDebugUtilsMessengerCallbackDataEXT cd = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, NULL, 0,
            "apps-vkmsg/probe:1", 0, "probe delivered by the ICD", 0, NULL, 0, NULL, 0, NULL };
        if (s) s(g_inst, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &cd);
        else nvlog("vk: NVK messages probe: vkSubmitDebugUtilsMessageEXT is missing");
    }
}

// Mesa owns the on-disk shader cache format (util_disk_cache) and versions its
// entries with MESA_SHADER_CACHE_VERSION.  The driver points that cache at a
// writable folder, so it must also give every driver build its own namespace:
// otherwise a rebuilt NAK/RADV, or a change in our shader contract, would read
// entries the previous build compiled.  The image UUID changes on every rebuild
// and the contract version covers our own pipeline, so the pair is exact.  A
// value the user set is never overridden.
static void nvmtl_set_mesa_cache_version(void)
{
    if (getenv("MESA_SHADER_CACHE_VERSION")) return;
    char ident[600] = "unknown";
    nvmtl_image_ident((const void *)&nvmtl_set_mesa_cache_version, ident, sizeof ident);
    const char *profile = nvmtl_app_profile_cache_tag();
    char tag[128];
    snprintf(tag, sizeof tag, "nvmtl-%s%s%s-%.16s", NVMTL_CACHE_CONTRACT_VERSION,
             (profile && *profile) ? "-" : "", (profile && *profile) ? profile : "", ident);
    setenv("MESA_SHADER_CACHE_VERSION", tag, 1);
    nvlog("vk: Mesa shader disk cache version %s", tag);
}

/* ---- Persistent VkPipelineCache ------------------------------------------
 *
 * NVK/RADV serialize their compiled pipelines into a VkPipelineCache blob.
 * Passing VK_NULL_HANDLE threw that work away and recompiled every pipeline on
 * every cold start.  The blob is keyed by device identity (vendor, device,
 * driver version, VkPhysicalDeviceProperties::pipelineCacheUUID) and the cache
 * contract version, stored as an NVC1 kind-PIPELINE record beside the shader
 * cache, and loaded before the first pipeline.  Flushes are debounced (at least
 * 16 new pipelines and 5 s since the last flush), never hold the submit lock,
 * and a process-exit flush is best effort.
 */
static PFN_vkCreatePipelineCache pvkCreatePipelineCache;
static PFN_vkDestroyPipelineCache pvkDestroyPipelineCache;
static PFN_vkGetPipelineCacheData pvkGetPipelineCacheData;
static PFN_vkMergePipelineCaches pvkMergePipelineCaches;
static pthread_mutex_t g_pipe_cache_lk = PTHREAD_MUTEX_INITIALIZER;
static char g_pipe_cache_path[PATH_MAX];
static int g_pipe_cache_path_ok;
static _Atomic unsigned g_pipe_cache_new;
static _Atomic long long g_pipe_cache_last_flush_ns;
static _Atomic int g_pipe_cache_dirty;
static _Atomic int g_pipe_cache_exit_armed;

static long long nvmtl_vk_now_ns(void) { return (long long)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

/* caller holds g_pipe_cache_lk */
static void nvmtl_pipe_cache_flush_locked(const char *why) {
    if (!g_vk_pipe_cache || !pvkGetPipelineCacheData || !g_pipe_cache_path_ok) return;
    if (!atomic_load_explicit(&g_pipe_cache_dirty, memory_order_relaxed)) return;
    size_t sz = 0;
    if (pvkGetPipelineCacheData(g_dev, g_vk_pipe_cache, &sz, NULL) != VK_SUCCESS || sz == 0) return;
    if (sz > NVMTL_CACHE_PIPELINE_MAX_BYTES) {
        static _Atomic unsigned said;
        if (atomic_fetch_add(&said, 1) < 4)
            nvlog("vk pipeline cache: NOT flushed, %zu B over the %u B bound", sz, NVMTL_CACHE_PIPELINE_MAX_BYTES);
        return;
    }
    NSMutableData *blob = [NSMutableData dataWithLength:sz];
    if (!blob) return;
    size_t got = sz;
    if (pvkGetPipelineCacheData(g_dev, g_vk_pipe_cache, &got, blob.mutableBytes) != VK_SUCCESS) return;
    if (got == 0 || got > NVMTL_CACHE_PIPELINE_MAX_BYTES) return;
    blob.length = got;
    if (!nvmtl_cache_store_record(blob, @(g_pipe_cache_path), NVMTL_CACHE_KIND_PIPELINE)) {
        static _Atomic unsigned said;
        if (atomic_fetch_add(&said, 1) < 4) nvlog("vk pipeline cache: store failed for %s", g_pipe_cache_path);
        return;
    }
    atomic_store(&g_pipe_cache_dirty, 0);
    atomic_store(&g_pipe_cache_new, 0);
    atomic_store(&g_pipe_cache_last_flush_ns, nvmtl_vk_now_ns());
    nvlog("vk pipeline cache: flushed %lu B (%s)", (unsigned long)got, why);
}

static void nvmtl_pipe_cache_flush_exit(void) {
    if (!g_vk_pipe_cache || !atomic_load_explicit(&g_pipe_cache_dirty, memory_order_relaxed)) return;
    if (pthread_mutex_trylock(&g_pipe_cache_lk) != 0) return;   /* never stall shutdown */
    nvmtl_pipe_cache_flush_locked("exit");
    pthread_mutex_unlock(&g_pipe_cache_lk);
}

/* Called after every successful pipeline compile.  The counter and the clock
 * gate the flush; a burst of compiles costs one serialization, not one per
 * pipeline. */
static void nvmtl_pipe_cache_note_pipeline(void) {
    if (!g_vk_pipe_cache) return;
    atomic_store(&g_pipe_cache_dirty, 1);
    const unsigned n = atomic_fetch_add(&g_pipe_cache_new, 1) + 1;
    if (n < 16) return;
    const long long now = nvmtl_vk_now_ns();
    const long long last = atomic_load_explicit(&g_pipe_cache_last_flush_ns, memory_order_relaxed);
    if (last && now - last < 5LL * 1000 * 1000 * 1000) return;
    if (pthread_mutex_trylock(&g_pipe_cache_lk) != 0) return;
    if (atomic_load_explicit(&g_pipe_cache_new, memory_order_relaxed) >= 16)
        nvmtl_pipe_cache_flush_locked("debounced");
    pthread_mutex_unlock(&g_pipe_cache_lk);
}

static void nvmtl_pipe_cache_open(const VkPhysicalDeviceProperties *pp) {
    if (!pp) return;
    const char *off = getenv("NVMTL_DISABLE_VK_PIPELINE_CACHE");
    if (off && off[0] == '1') {
        nvlog("vk pipeline cache: DISABLED by NVMTL_DISABLE_VK_PIPELINE_CACHE=1");
        return;
    }
    pvkCreatePipelineCache = (PFN_vkCreatePipelineCache)pvkGetDeviceProcAddr(g_dev, "vkCreatePipelineCache");
    pvkDestroyPipelineCache = (PFN_vkDestroyPipelineCache)pvkGetDeviceProcAddr(g_dev, "vkDestroyPipelineCache");
    pvkGetPipelineCacheData = (PFN_vkGetPipelineCacheData)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineCacheData");
    pvkMergePipelineCaches = (PFN_vkMergePipelineCaches)pvkGetDeviceProcAddr(g_dev, "vkMergePipelineCaches");
    if (!pvkCreatePipelineCache || !pvkGetPipelineCacheData) {
        nvlog("vk pipeline cache: entry points missing (create %s, getData %s) - pipeline caches stay disabled",
              pvkCreatePipelineCache ? "present" : "ABSENT", pvkGetPipelineCacheData ? "present" : "ABSENT");
        pvkCreatePipelineCache = NULL; pvkDestroyPipelineCache = NULL; pvkGetPipelineCacheData = NULL;
        return;
    }
    nvmtl_pipeline_cache_key_inputs in;
    memset(&in, 0, sizeof in);
    in.vendor_id = pp->vendorID;
    in.device_id = pp->deviceID;
    in.driver_version = pp->driverVersion;
    memcpy(in.pipeline_cache_uuid, pp->pipelineCacheUUID, sizeof in.pipeline_cache_uuid);
    uint8_t key[CC_SHA256_DIGEST_LENGTH];
    if (nvmtl_pipeline_cache_key(&in, key) != 0) return;
    NSString *path = nvmtl_lowcache_path("vkpipe1", key, NULL, "nvc1");
    if (!path || ![path getFileSystemRepresentation:g_pipe_cache_path maxLength:sizeof g_pipe_cache_path]) {
        nvlog("vk pipeline cache: no writable cache folder - not persisted");
        return;
    }
    g_pipe_cache_path_ok = 1;

    NSData *blob = nil;
    size_t rawlen = 0;
    uint8_t *raw = nvmtl_cache_read_file(g_pipe_cache_path,
                                         NVMTL_CACHE_PIPELINE_MAX_BYTES + NVMTL_CACHE_HEADER_BYTES, &rawlen);
    if (raw) {
        const uint8_t *payload = NULL; size_t payload_len = 0;
        const int rc = nvmtl_cache_decode(raw, rawlen, NVMTL_CACHE_PIPELINE_MAX_BYTES,
                                          NVMTL_CACHE_KIND_PIPELINE, &payload, &payload_len);
        if (rc == NVMTL_CACHE_OK) blob = [NSData dataWithBytes:payload length:payload_len];
        else nvlog("vk pipeline cache: rejected %s: %s", path.lastPathComponent.UTF8String, nvmtl_cache_errstr(rc));
        free(raw);
    }

    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0,
                                     blob.length, blob.length ? blob.bytes : NULL };
    g_vk_pipe_cache = VK_NULL_HANDLE;
    VkResult r = pvkCreatePipelineCache(g_dev, &ci, NULL, &g_vk_pipe_cache);
    if (r != VK_SUCCESS && blob.length) {
        nvlog("vk pipeline cache: create with %lu B from disk -> %d; retrying fresh (never fails device init)",
              (unsigned long)blob.length, (int)r);
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        g_vk_pipe_cache = VK_NULL_HANDLE;
        r = pvkCreatePipelineCache(g_dev, &ci, NULL, &g_vk_pipe_cache);
    }
    if (r != VK_SUCCESS || !g_vk_pipe_cache) {
        nvlog("vk pipeline cache: vkCreatePipelineCache -> %d; pipelines compile without a cache", (int)r);
        g_vk_pipe_cache = VK_NULL_HANDLE;
        return;
    }
    if (!atomic_exchange(&g_pipe_cache_exit_armed, 1)) (void)atexit(nvmtl_pipe_cache_flush_exit);
    atomic_store(&g_pipe_cache_last_flush_ns, nvmtl_vk_now_ns());
    if (blob.length) nvlog("vk pipeline cache: loaded %lu B from %s", (unsigned long)blob.length, g_pipe_cache_path);
    else nvlog("vk pipeline cache: created fresh at %s", g_pipe_cache_path);
}

static int nvmtl_vk_initialize(void)
{
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    g_state = -1;
    return -1;
#else
    if (g_state) return g_state == 1 ? 0 : -1;
    g_state = -1;
    nvmtl_set_mesa_cache_version();
    if (!getenv("NVRM_FLUSH_TIMEOUT_MS")) {
        char budget[32]; snprintf(budget, sizeof budget, "%ld", nvmtl_gpu_wait_budget_ms());
        setenv("NVRM_FLUSH_TIMEOUT_MS", budget, 1);
        nvlog("vk: GPU wait budget %s ms for %s (WindowServer keeps 5000 - a frozen desktop is worse than a dropped frame)", budget, getprogname());
    }
    if (!getenv("MESA_SHADER_CACHE_DIR") && !getenv("XDG_CACHE_HOME") && !getenv("NVMTL_NO_MESA_CACHE_DIR")) {
        const char *home = getenv("HOME");
        if (!home || access(home, W_OK) != 0) {
            char ucd[PATH_MAX], dir[PATH_MAX];
            const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd);
            if (n > 0 && n <= sizeof ucd && snprintf(dir, sizeof dir, "%snvmtl-mesa", ucd) < (int)sizeof dir) {
                mkdir(dir, 0700);
                if (access(dir, W_OK) == 0) { setenv("MESA_SHADER_CACHE_DIR", dir, 1);
                    nvlog("vk: %s has no writable HOME (%s) - Mesa shader disk cache at %s", getprogname(), home ?: "unset", dir); }
                else nvlog("vk: %s: no writable Mesa cache dir (%s) - NAK recompiles every start", getprogname(), dir);
            }
        }
    }
    /* Belt-and-suspenders for the W32 pin (NVMTL_COMPUTE_WAVE_SIZE=32) on AMD RADV: the Vulkan requiredSubgroupSize
       is valid only for a threadgroup that is a whole number of subgroups, so e.g. 48 x 1 x 1 is built unpinned and ACO
       picks wave64 for it. RADV_PERFTEST=cswave32 makes ACO compile every compute shader for wave32 instead. RADV reads
       the variable once at initialization, so it goes into the environment BEFORE the driver is dlopen'ed. */
    if (nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE")) == 32 && nvmtl_vk_vendor() == 0x1002) {
        const char *icd = NVMTL_ICD_LIB;
        const char *base = strrchr(icd, '/');
        base = base ? base + 1 : icd;
        if (strstr(base, "radeon")) {
            char pt[256];
            if (nvmtl_radv_perftest_with_cswave32(getenv("RADV_PERFTEST"), pt, sizeof pt)) {
                setenv("RADV_PERFTEST", pt, 1);
                nvlog("vk: RADV_PERFTEST=%s set before RADV dlopen (compute wave32 belt-and-suspenders)", pt);
            } else nvlog("vk: RADV_PERFTEST is too long to add cswave32 (%zu chars) - compute runs without the belt-and-suspenders", strlen(getenv("RADV_PERFTEST") ?: ""));
        }
    }
    g_lib = dlopen(NVMTL_ICD_LIB, RTLD_NOW | RTLD_LOCAL);
    if (g_lib) {
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr)
            pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vk_icdGetInstanceProcAddr");
        if (pvkGetInstanceProcAddr) {
            char vid[1200];
            nvlog("vk: driver opened directly: %s (image %s)", NVMTL_ICD_LIB, nvmtl_image_ident((const void *)pvkGetInstanceProcAddr, vid, sizeof vid));
            { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_sysconf", (void *)nvmtl_sysconf);
              if (rb <= 0) nvlog("vk: memory-size fallback missing: _sysconf not rebound in %s (%d) -- sandboxed apps may have no device", NVMTL_ICD_LIB, rb); }
            if ((getuid() != geteuid() || getgid() != getegid()) && !getenv("NVMTL_NO_MESA_CACHE_DIR")) {
                const int ru = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_getuid", (void *)nvmtl_icd_getuid);
                const int rg = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_getgid", (void *)nvmtl_icd_getgid);
                nvlog("vk: %s runs as uid %d over %d: the driver sees the effective ids, so its shader disk cache stays on (%d+%d pointers)",
                      getprogname(), (int)geteuid(), (int)getuid(), ru, rg);
            }
            if (nvmtl_vk_vendor() == 0x10de) { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_open", (void *)nvmtl_icd_open);
              if (rb <= 0) nvlog("vk: owned handle fallback missing: _open not rebound in %s (%d)", NVMTL_ICD_LIB, rb); }
            /* RADV's Darwin winsys can hand us its N48N connection (the one
             * that receives submit tickets). A missing/older ABI keeps the old
             * path; the provider is opt-in through NVMTL_PHX_SURFSHARE. */
            nvmtl_surf_share_register_provider(g_lib);
            pnvk_stage_import = (void (*)(const nvmtl_vram_rec *))dlsym(g_lib, "nvmtl_nvk_stage_import");
            pnvk_surface_dirty = (uint32_t (*)(VkDevice, uint32_t, uint32_t))dlsym(g_lib, "nvmtl_nvk_surface_dirty");
            pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_contract_v1");
            pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_image_v1");
            pnvk_sparse = (int (*)(void))dlsym(g_lib, "nvmtl_nvk_sparse_bind_v1");
        }
        else { nvlog("vk: %s has no vkGetInstanceProcAddr", NVMTL_ICD_LIB); dlclose(g_lib); g_lib = NULL; }
    } else {
        nvlog("vk: dlopen(%s): %s", NVMTL_ICD_LIB, dlerror());
    }
    if (!pvkGetInstanceProcAddr) {
        if (!getenv("VK_ICD_FILENAMES")) setenv("VK_ICD_FILENAMES", NVMTL_ICD, 1);
        g_lib = dlopen(NVMTL_LOADER, RTLD_NOW | RTLD_LOCAL);
        if (!g_lib) { nvlog("vk: dlopen(%s): %s", NVMTL_LOADER, dlerror()); return -1; }
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr) { nvlog("vk: no vkGetInstanceProcAddr"); return -1; }
        nvlog("vk: fell back to the loader at %s", NVMTL_LOADER);
    }
    pvkCreateInstance = (PFN_vkCreateInstance)pvkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!pvkCreateInstance) { nvlog("vk: no vkCreateInstance"); return -1; }

    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "NVMTLDriver", 1, "NVMTL", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 0, NULL };
    VKCK(nvmtl_vkmsg_create_instance(&ici), "vkCreateInstance");
    nvmtl_vkmsg_arm();
    INSTANCE_FNS(LOAD_I)

    uint32_t n = 0; VkResult er = pvkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (er != VK_SUCCESS || !n) {
        nvlog("vk: zero physical devices through this ICD — vkEnumeratePhysicalDevices -> VkResult %d, count %u, in %s (uid %u euid %u): %s",
              (int)er, n, getprogname(), (unsigned)getuid(), (unsigned)geteuid(),
              er != VK_SUCCESS ? "the ENUMERATION failed, so NVK could not reach the device (not an absent GPU)"
                               : "the enumeration SUCCEEDED and found no device through this ICD");
        return -1; }
    nvlog("vk: pdev %u physical device(s) through this ICD (VkResult %d)", n, (int)er);
    VkPhysicalDevice pds[8];
    if (n > 8 || pvkEnumeratePhysicalDevices(g_inst, &n, pds) != VK_SUCCESS || !n) {
        nvlog("vk: physical device enumeration failed or exceeded capacity"); return -1;
    }
    VkPhysicalDeviceProperties pp = {};
    unsigned matches = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties candidate; pvkGetPhysicalDeviceProperties(pds[i], &candidate);
        if (candidate.vendorID == g_vendor && candidate.deviceID == g_pci_device) {
            g_pdev = pds[i]; pp = candidate; matches++;
        }
    }
    if (matches != 1) {
        nvlog("vk: expected one physical device for accelerator %04x:%04x, found %u", g_vendor, g_pci_device, matches);
        g_pdev = VK_NULL_HANDLE; return -1;
    }
    snprintf(g_name, sizeof g_name, "%s", pp.deviceName);
    g_lim = pp.limits;
    g_device_id = pp.deviceID;
    { VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV };
      VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sm };
      pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_sm_count = sm.shaderSMCount;
      nvlog("vk: limits — image array layers %u, shared memory %u B, workgroup %ux%ux%u (%u invocations), SMs %u",
            g_lim.maxImageArrayLayers, g_lim.maxComputeSharedMemorySize, g_lim.maxComputeWorkGroupSize[0], g_lim.maxComputeWorkGroupSize[1],
            g_lim.maxComputeWorkGroupSize[2], g_lim.maxComputeWorkGroupInvocations, g_sm_count); }
    pvkGetPhysicalDeviceMemoryProperties(g_pdev, &g_memp);

    uint32_t qn = 0; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, NULL);
    VkQueueFamilyProperties qf[16]; if (qn > 16) qn = 16; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, qf);
    for (uint32_t i = 0; i < qn; i++)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) { g_qfam = i; g_qsparse = (qf[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0; break; }
    if (g_qfam == UINT32_MAX) { nvlog("vk: no graphics+compute queue family"); return -1; }
    g_timestamp_bits = qf[g_qfam].timestampValidBits;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g_qfam, 1, &prio };

    static const char *kWant[16] = { "VK_EXT_extended_dynamic_state3", "VK_EXT_depth_clip_enable", "VK_EXT_memory_budget",
                                    "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations",
                                    "VK_EXT_external_memory_host",
                                    "VK_EXT_image_drm_format_modifier",
                                    "VK_KHR_external_memory_fd",
                                    "VK_EXT_mutable_descriptor_type", "VK_KHR_cooperative_matrix", "VK_EXT_calibrated_timestamps", "VK_EXT_sample_locations", "VK_KHR_pipeline_executable_properties",
                                    "VK_EXT_provoking_vertex", "VK_KHR_vertex_attribute_divisor" };
    const char *exts[16]; uint32_t next = 0; int have[16] = {0};
    uint32_t na = 0;
    if (pvkEnumerateDeviceExtensionProperties &&
        pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, NULL) == VK_SUCCESS && na) {
        VkExtensionProperties *props = calloc(na, sizeof *props);
        if (props && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, props) == VK_SUCCESS)
            for (uint32_t i = 0; i < na; i++)
                for (int w = 0; w < 16; w++)
                    if (!have[w] && !strcmp(props[i].extensionName, kWant[w])) { have[w] = 1; exts[next++] = kWant[w]; }
        free(props);
    }
    /* Single-sample rendering uses its fixed center; only MSAA needs this extension. */
    if (have[12]) {
        PFN_vkGetPhysicalDeviceProperties2 props2 = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        g_sample_props = (VkPhysicalDeviceSampleLocationsPropertiesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &g_sample_props };
        if (props2) props2(g_pdev, &pp);
        g_sample_locations = props2 && g_lim.maxPushConstantsSize >= NVMTL_SAMPLE_POSITION_OFFSET + NVMTL_SAMPLE_POSITION_BYTES && g_sample_props.variableSampleLocations &&
            g_sample_props.maxSampleLocationGridSize.width >= 1 && g_sample_props.maxSampleLocationGridSize.height >= 1 &&
            (g_sample_props.sampleLocationSampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT) && g_sample_props.sampleLocationSubPixelBits == 4 &&
            g_sample_props.sampleLocationCoordinateRange[0] <= 0 && g_sample_props.sampleLocationCoordinateRange[1] >= 0.9375f;
    }
    g_dyn3 = have[0]; g_clip = have[0] && have[1]; g_budget_ext = have[2]; g_rt = have[3] && have[4] && have[5];
    g_host_import = have[6];
    g_linmod = have[7];
    g_extfd = have[8];
    { const char *e = getenv("NVMTL_PSTAT"); g_pstat = have[13] && e && *e == '1'; }
    g_mutable = have[9] && !getenv("NVMTL_NO_TEXBUF");
    nvlog("vk: par3 VK_EXT_mutable_descriptor_type %s — texture buffers %s", have[9] ? "present" : "ABSENT",
          g_mutable ? "ON (mutable texture/storage bands)" : have[9] ? "OFF (NVMTL_NO_TEXBUF)" : "OFF");
    nvlog("vk: VK_EXT_image_drm_format_modifier %s - a buffer texture's row pitch is %s", have[7] ? "present" : "ABSENT",
          have[7] ? "the app's own bytesPerRow (explicit DRM linear layout)" : "what LINEAR tiling picks; any other bytesPerRow is refused");
    nvlog("vk: VK_EXT_memory_budget %s — VRAM budget is %s", have[2] ? "present" : "ABSENT", have[2] ? "MEASURED" : "estimated at 70 %% of the card");
    nvlog("vk: %s %s · %s %s", kWant[0], have[0] ? "present" : "ABSENT", kWant[1], have[1] ? "present" : "ABSENT");
    VkPhysicalDeviceRayQueryFeaturesKHR rqf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, NULL, VK_TRUE };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rqf,
                                                            VK_TRUE, VK_FALSE, VK_FALSE, VK_FALSE, VK_TRUE };
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, g_rt ? (void *)&asf : NULL };
    v12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cmf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
    static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mdf;
    if (g_mutable) { mdf = (VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, v12.pNext, VK_TRUE }; v12.pNext = &mdf; }
    // RADV exports a fragment shader's depth or stencil through an epilog whenever depth or stencil test enable is a
    // dynamic state (ours are, Vulkan 1.3 core), but sets up its epilog cache only on a device with the extendedDynamicState
    // feature (or EDS3 colour states, GPL, shader objects) enabled. Every such shader -- the OpenGL depth blit under
    // glReadPixels (Chess), Metal's [[depth(any)]] -- dereferenced NULL in radv_shader_part_cache_get (2026-10-21), so the
    // feature, core in 1.3, is enabled by name.
    static VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds1;
    eds1 = (VkPhysicalDeviceExtendedDynamicStateFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, v12.pNext, VK_TRUE };
    v12.pNext = &eds1;
    static VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pef;
    if (g_pstat) { pef = (VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, v12.pNext, VK_TRUE }; v12.pNext = &pef; }
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clipf = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, NULL, VK_TRUE };
    if (g_clip) clipf.pNext = &v11;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT dyn3 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, g_clip ? (void *)&clipf : (void *)&v11 };
    dyn3.extendedDynamicState3PolygonMode = VK_TRUE;
    static VkPhysicalDeviceProvokingVertexFeaturesEXT pvf;
    if (g_dyn3 && have[14]) {
        PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceProvokingVertexFeaturesEXT qpv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT q3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, &qpv };
        VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q3 };
        if (gpf) gpf(g_pdev, &qf2);
        g_provoking = qpv.provokingVertexLast && q3.extendedDynamicState3ProvokingVertexMode;
        if (g_provoking) {
            dyn3.extendedDynamicState3ProvokingVertexMode = VK_TRUE;
            pvf = (VkPhysicalDeviceProvokingVertexFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT, dyn3.pNext, VK_TRUE, VK_FALSE };
            dyn3.pNext = &pvf;
        }
    }
    if (g_clip) dyn3.extendedDynamicState3DepthClipEnable = VK_TRUE;
    /* MTLVertexStepFunctionPerInstance with a stepRate other than 1 is a binding divisor; Metal's base instance is
       Vulkan's firstInstance, so non-zero first instances must work with it too. */
    static VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divf;
    if (have[15]) {
        PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        PFN_vkGetPhysicalDeviceProperties2 gpp = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR qd = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR };
        VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &qd };
        VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR dp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR };
        VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp };
        if (gpf && gpp) { gpf(g_pdev, &qf2); gpp(g_pdev, &pp); }
        g_divisor = qd.vertexAttributeInstanceRateDivisor && dp.supportsNonZeroFirstInstance;
        g_max_divisor = dp.maxVertexAttribDivisor;
        if (g_divisor) {
            divf = (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR,
                                                                        v12.pNext, VK_TRUE, VK_FALSE };
            v12.pNext = &divf;
        }
    }
    nvlog("vk: vertex step rates %s", g_divisor ? "ON (binding divisors)" : "OFF - per-instance data steps once per instance");
    {
        PFN_vkGetPhysicalDeviceFeatures2 gpf2 = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceVulkan12Features q12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR qcm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
        VkPhysicalDeviceVulkan11Features q11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, have[10] ? (void *)&qcm : NULL };
        q12.pNext = &q11;
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q12 };
        if (gpf2) gpf2(g_pdev, &f2);
        v12.shaderFloat16 = q12.shaderFloat16;
        v12.shaderInt8 = q12.shaderInt8;
        v12.vulkanMemoryModel = q12.vulkanMemoryModel;
        v12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModelDeviceScope;
        v11.storageBuffer16BitAccess = q11.storageBuffer16BitAccess;
        v11.uniformAndStorageBuffer16BitAccess = q11.uniformAndStorageBuffer16BitAccess;
        v11.shaderDrawParameters = q11.shaderDrawParameters;  /* [[base_vertex]] / [[base_instance]] (Blender 4.2) */
        g_feat_multiview = q11.multiview == VK_TRUE;
        g_float16 = q12.shaderFloat16 == VK_TRUE;
        g_vulkan_memory_model = q12.vulkanMemoryModel == VK_TRUE;
        g_vulkan_memory_device_scope = q12.vulkanMemoryModelDeviceScope == VK_TRUE;
        g_storage16 = q11.storageBuffer16BitAccess == VK_TRUE;
        g_uniform_storage16 = q11.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        unsigned tile_mask = 0;
        VkPhysicalDeviceCooperativeMatrixPropertiesKHR cp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR };
        if (have[10] && pvkGetPhysicalDeviceProperties2) {
            VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cp };
            pvkGetPhysicalDeviceProperties2(g_pdev, &p2);
            PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR get_tiles =
                (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
            uint32_t count = 0;
            if (get_tiles && get_tiles(g_pdev, &count, NULL) == VK_SUCCESS && count) {
                VkCooperativeMatrixPropertiesKHR *tiles = calloc(count, sizeof *tiles);
                if (tiles) {
                    for (uint32_t i = 0; i < count; ++i) tiles[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
                    if (get_tiles(g_pdev, &count, tiles) == VK_SUCCESS)
                        for (uint32_t i = 0; i < count; ++i) {
                            const VkCooperativeMatrixPropertiesKHR *t = &tiles[i];
                            if (t->MSize != 16 || t->NSize != 8 || (t->KSize != 8 && t->KSize != 16) ||
                                t->AType != VK_COMPONENT_TYPE_FLOAT16_KHR || t->BType != VK_COMPONENT_TYPE_FLOAT16_KHR ||
                                t->CType != t->ResultType || (t->CType != VK_COMPONENT_TYPE_FLOAT16_KHR && t->CType != VK_COMPONENT_TYPE_FLOAT32_KHR) ||
                                t->scope != VK_SCOPE_SUBGROUP_KHR || t->saturatingAccumulation) continue;
                            unsigned bit = (t->KSize == 16 ? 2u : 0u) + (t->CType == VK_COMPONENT_TYPE_FLOAT32_KHR ? 1u : 0u);
                            tile_mask |= 1u << bit;
                        }
                    free(tiles);
                }
            }
        }
        g_coop_matrix = have[10] && qcm.cooperativeMatrix && g_float16 && g_vulkan_memory_model &&
                        (cp.cooperativeMatrixSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) && tile_mask == 15;
        if (g_coop_matrix) { cmf.cooperativeMatrix = VK_TRUE; cmf.pNext = v12.pNext; v12.pNext = &cmf; }
        nvlog("vk: cooperative matrix %d, half arithmetic %d, storage16 %d/%d, Vulkan memory model %d/%d, tiles 0x%x",
              g_coop_matrix, g_float16, g_storage16, g_uniform_storage16, g_vulkan_memory_model, g_vulkan_memory_device_scope, tile_mask);
        v12.shaderBufferInt64Atomics = q12.shaderBufferInt64Atomics;
        v12.shaderSharedInt64Atomics = q12.shaderSharedInt64Atomics;
        g_atomic64_buffer = q12.shaderBufferInt64Atomics == VK_TRUE;
        g_atomic64_shared = q12.shaderSharedInt64Atomics == VK_TRUE;
        nvlog("vk: integer atomic64 buffer %d, shared %d", g_atomic64_buffer, g_atomic64_shared);
        v12.hostQueryReset = q12.hostQueryReset;
        g_host_query_reset = q12.hostQueryReset == VK_TRUE;
        v12.samplerMirrorClampToEdge = q12.samplerMirrorClampToEdge;
        g_sampler_mirror_clamp = q12.samplerMirrorClampToEdge == VK_TRUE;
        v12.scalarBlockLayout = q12.scalarBlockLayout; g_scalar_layout = q12.scalarBlockLayout == VK_TRUE;
        v12.shaderOutputLayer = q12.shaderOutputLayer; v12.shaderOutputViewportIndex = q12.shaderOutputViewportIndex;
        nvlog("vk: par1 shaderOutputLayer %d, shaderOutputViewportIndex %d", q12.shaderOutputLayer, q12.shaderOutputViewportIndex);
        const char *off = getenv("NVMTL_NO_BINDLESS");
        g_bindless = gpf2 && !(off && *off == '1') && q12.descriptorIndexing && q12.runtimeDescriptorArray &&
                     q12.shaderSampledImageArrayNonUniformIndexing && q12.descriptorBindingPartiallyBound &&
                     q12.descriptorBindingSampledImageUpdateAfterBind && q12.descriptorBindingUpdateUnusedWhilePending;
        if (g_bindless) {
            v12.descriptorIndexing = v12.runtimeDescriptorArray = v12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            v12.descriptorBindingPartiallyBound = v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
            v12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        }
        nvlog("vk: descriptor indexing %s - bindless textures %s", g_bindless ? "present" : (off && *off == '1') ? "DISABLED by NVMTL_NO_BINDLESS" : "ABSENT",
              g_bindless ? "ON (set 2)" : "OFF");
        /* Compute wave size (subgroup size) pinning, opt-in with NVMTL_COMPUTE_WAVE_SIZE=32|64. The default, auto,
           enables no feature and sends nothing: pipelines are built exactly as before. Both features are core 1.3
           (VK_EXT_subgroup_size_control), so only this VkPhysicalDeviceVulkan13Features struct is added. */
        g_wave.want = nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE"));
        if (g_wave.want) {
            VkPhysicalDeviceSubgroupSizeControlProperties wsp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES, NULL };
            VkPhysicalDeviceProperties2 wp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &wsp };
            VkPhysicalDeviceVulkan13Features q13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
            VkPhysicalDeviceFeatures2 wf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q13 };
            if (pvkGetPhysicalDeviceProperties2) pvkGetPhysicalDeviceProperties2(g_pdev, &wp);
            if (gpf2) gpf2(g_pdev, &wf);
            g_wave.min = wsp.minSubgroupSize; g_wave.max = wsp.maxSubgroupSize;
            /* the compute stage must accept a required subgroup size at all */
            const int usable = (wsp.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) && q13.subgroupSizeControl == VK_TRUE &&
                               wsp.minSubgroupSize <= g_wave.want && g_wave.want <= wsp.maxSubgroupSize && wsp.minSubgroupSize;
            if (usable) {
                static VkPhysicalDeviceVulkan13Features v13;   /* static: it stays on the device's feature chain */
                v13 = (VkPhysicalDeviceVulkan13Features){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, v12.pNext };
                v13.subgroupSizeControl = VK_TRUE;
                if (q13.computeFullSubgroups == VK_TRUE) { v13.computeFullSubgroups = VK_TRUE; g_wave.full = 1; }
                v12.pNext = &v13;
                g_wave.control = 1;
            }
            nvlog("vk: compute wave size pin %s (NVMTL_COMPUTE_WAVE_SIZE=%u): subgroupSizeControl %s, computeFullSubgroups %s, "
                  "subgroup size %u..%u, required size on the compute stage %s", g_wave.control ? "ON - every valid compute variant is required to be that size" : "OFF - the device cannot honour it, pipelines are built unpinned",
                  g_wave.want, q13.subgroupSizeControl == VK_TRUE ? "present" : "ABSENT", q13.computeFullSubgroups == VK_TRUE ? "present" : "ABSENT",
                  wsp.minSubgroupSize, wsp.maxSubgroupSize, (wsp.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) ? "supported" : "NOT supported");
        }
    }
    VkPhysicalDeviceFeatures supported; pvkGetPhysicalDeviceFeatures(g_pdev, &supported);
    g_feat_bc = supported.textureCompressionBC == VK_TRUE;
    nvlog("vk: caps — textureCompressionBC %d, multiview %d", g_feat_bc, g_feat_multiview);
    if (!supported.shaderInt64) { nvlog("vk: 64-bit shader addresses unavailable"); return -1; }
    VkPhysicalDeviceFeatures enabled = {0}; enabled.shaderInt64 = VK_TRUE;
    enabled.sampleRateShading = supported.sampleRateShading;
    enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
    g_occlusion_precise = supported.occlusionQueryPrecise == VK_TRUE;
    enabled.samplerAnisotropy = supported.samplerAnisotropy;
    enabled.imageCubeArray = supported.imageCubeArray;   // texturecube_array storage writes / sampled cube arrays (ImageCubeArray, SampledCubeArray)
    // Metal apps read past buffer ends and Apple GPUs tolerate it; on NVK an unchecked load off the end of a
    // mapping is an MMU FAULT_PTE that kills the channel (WoW at the login screen). Bounds-checked buffer and
    // vertex-fetch access turns those reads into zeros instead.
    enabled.robustBufferAccess = supported.robustBufferAccess;
    nvlog("vk: robustBufferAccess %s", supported.robustBufferAccess ? "ON (out-of-range buffer reads return zeros)" : "ABSENT - out-of-range buffer reads can fault the channel");
    g_sampler_anisotropy = supported.samplerAnisotropy == VK_TRUE;
    nvlog("vk: sampler anisotropy %d (max %g), mirror-clamp-to-edge %d", g_sampler_anisotropy,
          (double)g_lim.maxSamplerAnisotropy, g_sampler_mirror_clamp);
    enabled.tessellationShader = supported.tessellationShader; g_tess = supported.tessellationShader == VK_TRUE;
    enabled.vertexPipelineStoresAndAtomics = supported.vertexPipelineStoresAndAtomics;
    enabled.independentBlend = supported.independentBlend; g_indep = supported.independentBlend == VK_TRUE;
    enabled.alphaToOne = supported.alphaToOne; g_a2one = supported.alphaToOne == VK_TRUE;
    enabled.dualSrcBlend = supported.dualSrcBlend; g_dual = supported.dualSrcBlend == VK_TRUE;
    enabled.wideLines = supported.wideLines; g_wide = supported.wideLines == VK_TRUE;
    nvlog("vk: sel1 wideLines %s (range %g..%g)", g_wide ? "AVAILABLE" : "ABSENT", (double)g_lim.lineWidthRange[0], (double)g_lim.lineWidthRange[1]);
    nvlog("vk: par2 dualSrcBlend %s", g_dual ? "AVAILABLE" : "ABSENT");
    if (pnvk_sparse && pnvk_sparse() == 1 && supported.sparseBinding) { enabled.sparseBinding = VK_TRUE; g_sparse = 1; }
    nvlog("vk: alphaToCoverage always, alphaToOne %s", g_a2one ? "AVAILABLE" : "ABSENT");
    nvlog("vk: tessellation %s, vertex-stage stores %s", g_tess ? "AVAILABLE" : "ABSENT", supported.vertexPipelineStoresAndAtomics ? "on" : "off");
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, g_dyn3 ? (const void *)&dyn3 : (const void *)&v11, 0,
                               1, &qci, 0, NULL, next, next ? exts : NULL, &enabled };
    VKCK(pvkCreateDevice(g_pdev, &dci, NULL, &g_dev), "vkCreateDevice");
    DEVICE_FNS(LOAD_D)
    nvmtl_pipe_cache_open(&pp);
    if (g_pstat) { p_pstat_props = (PFN_vkGetPipelineExecutablePropertiesKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutablePropertiesKHR");
                   p_pstat_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutableStatisticsKHR");
                   if (!p_pstat_props || !p_pstat_stats) g_pstat = 0;
                   nvlog("pstat: per-pipeline compile statistics %s", g_pstat ? "ON (NVMTL_PSTAT=1)" : "unavailable"); }
    { extern void nvmtl_bl_hook_destroy(void); nvmtl_bl_hook_destroy(); }
    if (g_sample_locations) {
        pvkCmdSetSampleLocationsEXT = (PFN_vkCmdSetSampleLocationsEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetSampleLocationsEXT");
        if (!pvkCmdSetSampleLocationsEXT) g_sample_locations = 0;
    }
    if (g_sample_loader_unwrapped) {
        pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLGetSampleDepthContractV1");
        pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLVerifySampleDepthImageV1");
        nvlog("vk: sample-depth loader diagnostic unique_handles=false; synchronization/core validation retained");
    }

    if (g_sample_locations && (!pnvk_sample_depth_contract || !pnvk_sample_depth_image ||
        pnvk_sample_depth_contract(g_dev, &g_sample_depth_flags, &g_sample_depth_counts) != VK_SUCCESS ||
        (g_sample_depth_flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED ||
        (g_sample_depth_counts & 0xf) != 0xf)) g_sample_locations = 0;
    nvlog("vk: sample locations backend %d; Metal capability pending native qualification", g_sample_locations);
    if (have[11] && g_timestamp_bits && g_timestamp_bits <= 64 &&
        isfinite(g_lim.timestampPeriod) && g_lim.timestampPeriod > 0) {
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT domains =
            (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
        uint32_t n = 0;
        if (domains && domains(g_pdev, &n, NULL) == VK_SUCCESS && n && n <= 16) {
            VkTimeDomainEXT list[16];
            if (domains(g_pdev, &n, list) == VK_SUCCESS) {
                for (uint32_t i = 0; i < n; ++i) if (list[i] == VK_TIME_DOMAIN_DEVICE_EXT)
                    pvkGetCalibratedTimestampsEXT = (PFN_vkGetCalibratedTimestampsEXT)
                        pvkGetDeviceProcAddr(g_dev, "vkGetCalibratedTimestampsEXT");
            }
        }
    }
    pvkCmdSetLineWidth = (PFN_vkCmdSetLineWidth)pvkGetDeviceProcAddr(g_dev, "vkCmdSetLineWidth");
    if (g_wide && !pvkCmdSetLineWidth) { nvlog("vk: sel1 vkCmdSetLineWidth missing - wide lines OFF"); g_wide = 0; }
    if (g_rt) {
#define LOAD_RT(f) p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);
        LOAD_RT(vkCreateAccelerationStructureKHR) LOAD_RT(vkDestroyAccelerationStructureKHR) LOAD_RT(vkGetAccelerationStructureBuildSizesKHR)
        LOAD_RT(vkCmdBuildAccelerationStructuresKHR) LOAD_RT(vkGetAccelerationStructureDeviceAddressKHR) LOAD_RT(vkCmdCopyAccelerationStructureKHR)
        if (!pvkCreateAccelerationStructureKHR || !pvkGetAccelerationStructureBuildSizesKHR || !pvkCmdBuildAccelerationStructuresKHR ||
            !pvkGetAccelerationStructureDeviceAddressKHR) { nvlog("vk: ray tracing entry points missing — ray tracing OFF"); g_rt = 0; }
    }
    g_rt_desc = 0;
    if (g_rt) {
        const char *noas = getenv("NVMTL_MUT_NOAS");
        pvkGetDescriptorSetLayoutSupport =
            (PFN_vkGetDescriptorSetLayoutSupport)pvkGetDeviceProcAddr(g_dev, "vkGetDescriptorSetLayoutSupport");
        if (!g_mutable) {
            nvlog("vk: ray tracing acceleration-structure descriptors UNAVAILABLE — the mutable descriptor band is OFF");
        } else if (!nvmtl_rt_as_descriptor_allowed(noas)) {
            nvlog("vk: ray tracing acceleration-structure descriptors DISABLED by NVMTL_MUT_NOAS=%s", noas);
        } else if (!pvkGetDescriptorSetLayoutSupport) {
            nvlog("vk: ray tracing acceleration-structure descriptors UNAVAILABLE — vkGetDescriptorSetLayoutSupport missing");
        } else {
            /* CPU-only capability query: asks whether RADV accepts an AS inside a mutable descriptor.
               Zero command buffers, zero queue submissions. */
            static const VkDescriptorType asTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR };
            VkMutableDescriptorTypeListEXT asList = { 2, asTypes };
            VkMutableDescriptorTypeCreateInfoEXT asMci = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, 1, &asList };
            VkDescriptorSetLayoutBinding asBinding = { 0, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 1, VK_SHADER_STAGE_ALL, NULL };
            VkDescriptorSetLayoutCreateInfo asLci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &asMci, 0, 1, &asBinding };
            VkDescriptorSetLayoutSupport asSup = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT };
            pvkGetDescriptorSetLayoutSupport(g_dev, &asLci, &asSup);
            g_rt_desc = asSup.supported == VK_TRUE;
            nvlog("vk: ray tracing acceleration-structure descriptor band %s (MUTABLE_EXT {STORAGE_BUFFER, ACCELERATION_STRUCTURE_KHR} supported=%d)",
                  g_rt_desc ? "ACTIVE" : "REFUSED — ray tracing API will fail closed", asSup.supported == VK_TRUE ? 1 : 0);
        }
    }
    nvlog("vk: ray tracing %s", g_rt ? "AVAILABLE (acceleration structures + ray queries)" : "ABSENT");
    if (g_host_import) {
        pvkGetMemoryHostPointerPropertiesEXT = (PFN_vkGetMemoryHostPointerPropertiesEXT)
            pvkGetDeviceProcAddr(g_dev, "vkGetMemoryHostPointerPropertiesEXT");
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, NULL, 0 };
        VkPhysicalDeviceProperties2 hp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp };
        pvkGetPhysicalDeviceProperties2(g_pdev, &hp2);
        g_host_align = (size_t)hp.minImportedHostPointerAlignment;
        if (!pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || (g_host_align & (g_host_align - 1))) {
            nvlog("vk: host-pointer import OFF — entry point %s, alignment %zu (must be a power of two)",
                  pvkGetMemoryHostPointerPropertiesEXT ? "present" : "MISSING", g_host_align);
            g_host_import = 0; g_host_align = 0;
        }
    }
    nvlog("vk: newBufferWithBytesNoCopy: %s", g_host_import
          ? "imports the caller's pages (VK_EXT_external_memory_host)" : "must COPY — no host-pointer import on this device");
    if (g_dyn3) {
        VkPhysicalDeviceExtendedDynamicState3PropertiesEXT p3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p3 };
        pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_topo_any = p3.dynamicPrimitiveTopologyUnrestricted ? 1 : 0;
    }
    // RADV reports dynamicPrimitiveTopologyUnrestricted false, yet a pipeline whose topology is dynamic is compiled for an
    // unknown primitive class (vertices-per-primitive 3, NGG culling switched off per draw for points and lines;
    // radv_get_num_vertices_per_prim). Without this every point/line draw was dropped (WindowServer hairlines).
    // NVMTL_TOPO_ANY=0 drops them again.
    { const char *ta = getenv("NVMTL_TOPO_ANY");
      if (!g_topo_any && nvmtl_vk_vendor() == 0x1002 && !(ta && ta[0] == '0')) { g_topo_any = 1; nvlog("vk: G14 points/lines drawn on the dynamic-topology pipeline (RADV compiles it for an unknown class)"); } }
    nvlog("vk: G14 primitive topology is dynamic; points/lines on a triangle-class pipeline: %s", g_topo_any ? "yes" : "NO");
    if (g_dyn3) {
        pvkCmdSetPolygonModeEXT = (PFN_vkCmdSetPolygonModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetPolygonModeEXT");
        if (!pvkCmdSetPolygonModeEXT) { nvlog("vk: the extension is enabled but vkCmdSetPolygonModeEXT is missing — fill mode stays static"); g_dyn3 = 0; }
    }
    if (g_provoking) {
        pvkCmdSetProvokingVertexModeEXT = (PFN_vkCmdSetProvokingVertexModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetProvokingVertexModeEXT");
        if (!pvkCmdSetProvokingVertexModeEXT) g_provoking = 0;
    }
    nvlog("vk: provoking vertex %s", g_provoking ? "dynamic, first or last (Apple GL's setProvokingVertexMode:)" : "first only");
    if (g_clip) {
        pvkCmdSetDepthClipEnableEXT = (PFN_vkCmdSetDepthClipEnableEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetDepthClipEnableEXT");
        if (!pvkCmdSetDepthClipEnableEXT) { nvlog("vk: vkCmdSetDepthClipEnableEXT is missing — depth clip mode stays static"); g_clip = 0; }
    }
    pvkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)pvkGetDeviceProcAddr(g_dev, "vkCmdBindVertexBuffers2");
    pvkCreateRenderPass2 = (PFN_vkCreateRenderPass2)pvkGetDeviceProcAddr(g_dev, "vkCreateRenderPass2");
    pvkCreateBufferView = (PFN_vkCreateBufferView)pvkGetDeviceProcAddr(g_dev, "vkCreateBufferView");
    pvkDestroyBufferView = (PFN_vkDestroyBufferView)pvkGetDeviceProcAddr(g_dev, "vkDestroyBufferView");
    { VkPhysicalDeviceDepthStencilResolveProperties dsp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES };
      VkPhysicalDeviceProperties2 pp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dsp };
      pvkGetPhysicalDeviceProperties2(g_pdev, &pp2);
      g_dsr_depth_modes = dsp.supportedDepthResolveModes; g_dsr_stencil_modes = dsp.supportedStencilResolveModes;
      g_dsr_indep = dsp.independentResolve; g_dsr_indep_none = dsp.independentResolveNone;
      nvlog("vk: par1 vkCreateRenderPass2 %s; depth resolve modes 0x%x, stencil 0x%x, independent %u/%u", pvkCreateRenderPass2 ? "loaded" : "ABSENT",
            g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none); }
    nvlog("vk: apps-dyn dynamic vertex strides (vkCmdBindVertexBuffers2): %s", pvkCmdBindVertexBuffers2 ? "yes" : "NO — MTLBufferLayoutStrideDynamic pipelines are refused");
    pvkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);

    g_state = 1;
    nvlog("vk: UP in this Metal process — \"%s\" api %u.%u.%u, queue family %u", g_name,
          VK_VERSION_MAJOR(pp.apiVersion), VK_VERSION_MINOR(pp.apiVersion), VK_VERSION_PATCH(pp.apiVersion), g_qfam);
    return 0;
#endif
}
static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;
static void nvmtl_vk_initialize_once(void) { (void)nvmtl_vk_initialize(); }
int nvmtl_vk_init(void) {
    pthread_once(&g_vk_once, nvmtl_vk_initialize_once);
    return g_state == 1 ? 0 : -1;
}
const char *nvmtl_vk_device_name(void) { return g_state == 1 ? g_name : "(vulkan down)"; }
void nvmtl_vk_limits(uint32_t *layers, uint32_t *shared_bytes, uint32_t wg[3], uint32_t *wg_inv, uint32_t *sm) {
    int up = g_state == 1;
    if (layers) *layers = up ? g_lim.maxImageArrayLayers : 0;
    if (shared_bytes) *shared_bytes = up ? g_lim.maxComputeSharedMemorySize : 0;
    if (wg) { wg[0] = up ? g_lim.maxComputeWorkGroupSize[0] : 0; wg[1] = up ? g_lim.maxComputeWorkGroupSize[1] : 0; wg[2] = up ? g_lim.maxComputeWorkGroupSize[2] : 0; }
    if (wg_inv) *wg_inv = up ? g_lim.maxComputeWorkGroupInvocations : 0;
    if (sm) *sm = up ? g_sm_count : 0;
}

static PFN_vkGetPhysicalDeviceFormatProperties nvmtl_cap_format_props_fn(void)
{
    static PFN_vkGetPhysicalDeviceFormatProperties fp;
    if (!fp && pvkGetInstanceProcAddr && g_inst != VK_NULL_HANDLE)
        fp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    return fp;
}

static PFN_vkGetPhysicalDeviceImageFormatProperties nvmtl_cap_image_format_fn(void)
{
    static PFN_vkGetPhysicalDeviceImageFormatProperties fp;
    if (!fp && pvkGetInstanceProcAddr && g_inst != VK_NULL_HANDLE)
        fp = (PFN_vkGetPhysicalDeviceImageFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties");
    return fp;
}

static int nvmtl_cap_format_has(VkFormat fmt, VkFormatFeatureFlags want)
{
    PFN_vkGetPhysicalDeviceFormatProperties fp = nvmtl_cap_format_props_fn();
    if (!fp) return 0;
    VkFormatProperties props;
    memset(&props, 0, sizeof props);
    fp(g_pdev, fmt, &props);
    return (props.optimalTilingFeatures & want) == want;
}

/* supports32BitFloatFiltering is about R32Float, RG32Float and RGBA32Float
 * sampling through a linear filter. RADV reports that as the linear-filter
 * format feature on optimal tiling; the plugin maps all three formats. */
static uint32_t nvmtl_cap_probe_float32_linear(void)
{
    static const VkFormat fmts[3] = {
        VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT
    };
    const VkFormatFeatureFlags want =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    uint32_t mask = 0;
    for (unsigned i = 0; i < 3; i++)
        if (nvmtl_cap_format_has(fmts[i], want)) mask |= 1u << i;
    return mask;
}

/* supports32BitMSAA names six 32-bit integer formats for allocation and three
 * 32-bit float formats for resolve. Mirror the exact create call the plugin
 * makes (2D, optimal tiling, mutable format, colour attachment + transfer +
 * sampled) and require every carried MSAA size to be available for each. */
static uint32_t nvmtl_cap_probe_msaa32(void)
{
    static const VkFormat fmts[9] = {
        VK_FORMAT_R32_SFLOAT,       VK_FORMAT_R32G32_SFLOAT,   VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_FORMAT_R32_UINT,         VK_FORMAT_R32_SINT,
        VK_FORMAT_R32G32_UINT,      VK_FORMAT_R32G32_SINT,
        VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT,
    };
    PFN_vkGetPhysicalDeviceImageFormatProperties gifp = nvmtl_cap_image_format_fn();
    if (!gifp) return 0;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkSampleCountFlags carried = VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
    uint32_t mask = 0;
    for (unsigned i = 0; i < 9; i++) {
        VkImageFormatProperties props;
        memset(&props, 0, sizeof props);
        if (gifp(g_pdev, fmts[i], VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage,
                 VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, &props) != VK_SUCCESS) continue;
        if ((props.sampleCounts & carried) == carried) mask |= 1u << i;
    }
    return mask;
}

static uint32_t g_cap_float32_linear, g_cap_msaa32;
static pthread_once_t g_cap_once = PTHREAD_ONCE_INIT;
static void nvmtl_cap_probe_once(void)
{
    g_cap_float32_linear = nvmtl_cap_probe_float32_linear();
    g_cap_msaa32 = nvmtl_cap_probe_msaa32();
}

int nvmtl_vk_capability_snapshot(nvmtl_capability_snapshot *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (g_state != 1) return -1;
    out->framebuffer_color_samples =
        (uint32_t)(g_lim.framebufferColorSampleCounts & g_lim.sampledImageColorSampleCounts);
    out->framebuffer_depth_samples =
        (uint32_t)(g_lim.framebufferDepthSampleCounts & g_lim.sampledImageDepthSampleCounts);
    pthread_once(&g_cap_once, nvmtl_cap_probe_once);
    out->float32_linear_filter_formats = g_cap_float32_linear;
    out->msaa32_formats = g_cap_msaa32;
    out->bc_texture_compression = g_feat_bc ? 1u : 0u;
    out->multiview = g_feat_multiview ? 1u : 0u;
    /* setVertexAmplificationCount:viewMappings: is forwarded, not implemented:
     * the plugin cannot route two amplified views, so it must not claim it. */
    out->vertex_amplification_carried = 0;
    static int said;
    if (!said++)
        nvlog("caps: samples colour 0x%x depth 0x%x, 32-bit float linear 0x%x, 32-bit MSAA 0x%x, BC %d, multiview %d",
              out->framebuffer_color_samples, out->framebuffer_depth_samples, g_cap_float32_linear, g_cap_msaa32,
              g_feat_bc, g_feat_multiview);
    return 0;
}

void nvmtl_vk_pubcaps(uint32_t *color_samples, uint32_t *depth_samples, uint64_t *max_storage_range, uint64_t *linear_align) {
    int up = g_state == 1;
    if (color_samples) *color_samples = up ? (uint32_t)(g_lim.framebufferColorSampleCounts & g_lim.sampledImageColorSampleCounts) : 0;
    if (depth_samples) *depth_samples = up ? (uint32_t)(g_lim.framebufferDepthSampleCounts & g_lim.sampledImageDepthSampleCounts) : 0;
    if (max_storage_range) *max_storage_range = up ? (uint64_t)g_lim.maxStorageBufferRange : 0;
    if (linear_align) {
        uint64_t a = up ? (uint64_t)g_lim.optimalBufferCopyRowPitchAlignment : 0;
        uint64_t t = up ? (uint64_t)g_lim.minTexelBufferOffsetAlignment : 0;
        *linear_align = a > t ? a : t;
    }
}

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want
                && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)i;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

#define NVMTL_POOL_BLOCK (32u << 20)
#define NVMTL_POOL_FIRST (4u << 20)   // a process's first pool block; each next one doubles the pool, up to the block cap
#define NVMTL_POOL_MAX   (4u << 20)
#define NVMTL_POOL_KEEP  2
static size_t g_bar1_bytes; static int g_bar1_off;
static int bar1_on(void)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("NVMTL_SHARED_VRAM"); env = e && e[0] == '1';
        if (!env) nvlog("vk: shared-in-VRAM off - Shared stays in system RAM at every size (batch 56 default; NVMTL_SHARED_VRAM=1 opts in)"); }
    return env;
}
static int bar1_memtype(uint32_t bits, VkDeviceSize size)
{
    if (g_bar1_off) return -1;
    if (!bar1_on()) { g_bar1_off = 1; return -1; }
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) {
        if (!(bits & (1u << i)) || (g_memp.memoryTypes[i].propertyFlags & want) != want) continue;
        VkDeviceSize heap = g_memp.memoryHeaps[g_memp.memoryTypes[i].heapIndex].size;
        VkDeviceSize budget = heap > (256ull << 20) ? heap - (256ull << 20) : 0;
        { static long long cap = -2; if (cap == -2) { const char *e = getenv("NVMTL_SHARED_VRAM_BUDGET_MB"); cap = (e && *e) ? atoll(e) : -1; }
          if (cap >= 0 && ((VkDeviceSize)cap << 20) < budget) budget = (VkDeviceSize)cap << 20; }
        { static int said; if (!said++) nvlog("vk: shared-in-VRAM: memory type %u flags 0x%x heap %u of %llu MB, budget %llu MB",
              i, g_memp.memoryTypes[i].propertyFlags, g_memp.memoryTypes[i].heapIndex, (unsigned long long)(heap >> 20), (unsigned long long)(budget >> 20)); }
        if (g_bar1_bytes + size > budget) { static int full; if (!full++) nvlog("vk: shared-in-VRAM budget full (%zu + %llu > %llu bytes) - system RAM from here", g_bar1_bytes, (unsigned long long)size, (unsigned long long)budget); return -1; }
        return (int)i;
    }
    { static int said; if (!said++) nvlog("vk: shared-in-VRAM: no DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT type in bits 0x%x", bits); }
    return -1;
}
static int  pool_buffer_create(size_t size, nvk_buffer *out);
static int  pool_buffer_create_in(int vram, size_t size, nvk_buffer *out);
static int  vpool_on(void);
static void pool_buffer_release(nvk_buffer *b);
#define NVMTL_BUFPARK_N     32
#define NVMTL_BUFPARK_BYTES (256ull << 20)
#define NVMTL_BUFPARK_MAX1  (64ull << 20)
static pthread_mutex_t g_bpark_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_bpark[NVMTL_BUFPARK_N];
static unsigned g_bpark_n;
static uint64_t g_bpark_bytes;
static _Atomic uint64_t g_bpark_parked, g_bpark_reused, g_bpark_evicted, g_bpark_drained;
static int bpark_on(void)
{
    static int on = -1;
    if (on < 0) { on = !getenv("NVMTL_NO_BUFREUSE");
        nvlog("buffer park: %s (NVMTL_NO_BUFREUSE=%s)", on ? "a dead MTLBuffer's memory is reused by the next create of its exact size and placement"
              : "OFF - every dead buffer is freed", getenv("NVMTL_NO_BUFREUSE") ?: "unset"); }
    return on;
}
static int bpark_kind(const nvk_buffer *b) { return b->bar1 ? 2 : b->map ? 1 : 0; }
static void bpark_census(const char *what)
{
    const uint64_t n = atomic_load(&g_bpark_parked) + atomic_load(&g_bpark_reused);
    if (n & (n - 1)) return;
    nvlog("buffer park (%s): %llu parked, %llu reused, %llu evicted, %llu drained; %u held, %llu bytes", what,
          (unsigned long long)atomic_load(&g_bpark_parked), (unsigned long long)atomic_load(&g_bpark_reused),
          (unsigned long long)atomic_load(&g_bpark_evicted), (unsigned long long)atomic_load(&g_bpark_drained),
          g_bpark_n, (unsigned long long)g_bpark_bytes);
}
static void bpark_free(nvk_buffer *b)
{
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->map && pvkUnmapMemory) pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem);
    if (b->bar1) g_bar1_bytes -= b->alloc;
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc;
    memset(b, 0, sizeof *b);
}
static int bpark_take(size_t size, int host_visible, nvk_buffer *out)
{
    if (!bpark_on()) return -1;
    const int want = host_visible == 2 ? 2 : host_visible ? 1 : 0;
    int hit = -1; nvk_buffer got;
    pthread_mutex_lock(&g_bpark_lock);
    for (unsigned k = g_bpark_n; k-- > 0; ) {
        const int kind = bpark_kind(&g_bpark[k]);
        if (g_bpark[k].size == size && (kind == want || (want == 2 && kind == 1 && g_bar1_off))) { hit = (int)k; break; } }
    if (hit >= 0) {
        got = g_bpark[hit]; g_bpark_bytes -= got.alloc;
        memmove(&g_bpark[hit], &g_bpark[hit + 1], (g_bpark_n - (unsigned)hit - 1) * sizeof got); g_bpark_n--;
    }
    pthread_mutex_unlock(&g_bpark_lock);
    if (hit < 0) return -1;
    *out = got; g_buf_made++;
    atomic_fetch_add(&g_bpark_reused, 1); bpark_census("reuse");
    return 0;
}
static void bpark_drain_private(void)
{
    nvk_buffer out[NVMTL_BUFPARK_N]; unsigned nout = 0;
    pthread_mutex_lock(&g_bpark_lock);
    unsigned w = 0;
    for (unsigned k = 0; k < g_bpark_n; k++) {
        if (bpark_kind(&g_bpark[k]) == 0) { g_bpark_bytes -= g_bpark[k].alloc; out[nout++] = g_bpark[k]; }
        else g_bpark[w++] = g_bpark[k]; }
    g_bpark_n = w;
    pthread_mutex_unlock(&g_bpark_lock);
    for (unsigned k = 0; k < nout; k++) bpark_free(&out[k]);
    if (nout) { atomic_fetch_add(&g_bpark_drained, nout);
        nvlog("buffer park: VRAM wall refused - drained %u parked Private buffers", nout); }
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out);
static pthread_mutex_t nvmtl_submit_mutex;
static uint64_t g_res3_made, g_res3_madesys, g_res3_off, g_res3_on, g_res3_off_b, g_res3_on_b;
void nvmtl_vk_res3_stats(uint64_t out[6]) { out[0] = g_res3_made; out[1] = g_res3_madesys; out[2] = g_res3_off; out[3] = g_res3_on;
    out[4] = g_res3_off_b >> 20; out[5] = g_res3_on_b >> 20; }
static int nvmtl_vk_sparse_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SPARSE_BUF"), *r = getenv("NVMTL_NO_RES2");
        on = g_sparse && g_qsparse && !(e && e[0] == '1') && !(r && r[0] == '1');
        nvlog("residency (res3): Private buffers >= 1 MiB %s (NVK sparse bind %s, queue sparse %s, NVMTL_NO_SPARSE_BUF=%s)",
              on ? "get a STABLE GPU address whose memory pages" : "as before (fixed memory)",
              g_sparse ? "present" : "ABSENT", g_qsparse ? "yes" : "no", e ? e : "unset");
    }
    return on;
}
static int nvmtl_vk_sparse_bind(VkBuffer b, int unbind_first, VkDeviceMemory mem, VkDeviceSize size)
{
    VkSparseMemoryBind mb[2]; uint32_t n = 0;
    if (unbind_first) mb[n++] = (VkSparseMemoryBind){ 0, size, VK_NULL_HANDLE, 0, 0 };
    if (mem) mb[n++] = (VkSparseMemoryBind){ 0, size, mem, 0, 0 };
    VkSparseBufferMemoryBindInfo bbi = { b, n, mb };
    VkBindSparseInfo bsi = { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 1, &bbi, 0, NULL, 0, NULL, 0, NULL };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 }; VkFence f = VK_NULL_HANDLE;
    if (pvkCreateFence(g_dev, &fci, NULL, &f) != VK_SUCCESS) return -1;
    pthread_mutex_lock(&nvmtl_submit_mutex);
    VkResult r = g_state == 1 ? pvkQueueBindSparse(g_queue, 1, &bsi, f) : VK_ERROR_DEVICE_LOST;
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    if (r == VK_SUCCESS) r = pvkWaitForFences(g_dev, 1, &f, VK_TRUE, 5000000000ull);
    pvkDestroyFence(g_dev, f, NULL);
    if (r != VK_SUCCESS) nvlog("residency (res3): vkQueueBindSparse(%s%s, %llu MB) -> %d", unbind_first ? "unbind + " : "",
                               mem ? "bind" : "nothing", (unsigned long long)(size >> 20), r);
    return r == VK_SUCCESS ? 0 : -1;
}
static int nvmtl_vk_sysmem_type(uint32_t bits)
{
    for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
        if ((bits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)k;
    return -1;
}
static int nvmtl_vk_buffer_create_sparse(size_t size, nvk_buffer *out)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, VK_BUFFER_CREATE_SPARSE_BINDING_BIT, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
    uint64_t bfree = 0, bbud = 0, bused = 0; int bmeas = 0;
    int sys = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, 0 };
    VkDeviceMemory m = VK_NULL_HANDLE; VkResult ar = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!sys) { int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS) { int mt = nvmtl_vk_sysmem_type(mr.memoryTypeBits); sys = 1;
                            if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS || nvmtl_vk_sparse_bind(b, 0, m, mr.size)) {
        if (m) pvkFreeMemory(g_dev, m, NULL);
        pvkDestroyBuffer(g_dev, b, NULL);
        static unsigned n; if (n++ < 4) nvlog("residency (res3): a %zu-byte stable-address buffer was refused (alloc %d) - the old path", size, ar);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = size; out->alloc = mr.size; out->sparse = 1; out->sysmem = sys;
    g_alloc_bytes += mr.size; g_buf_made++; g_res3_made++;
    if (!sys) nvmtl_vk_budget_charge(mr.size);
    else { g_res3_madesys++; g_buf_vram_refused++;
           nvlog("vk: private buffer of %zu bytes REFUSED VRAM (our soft gate) -> system memory under a stable address (res3): %llu MB free, "
                 "heapUsage %llu of budget %llu MB, %llu refused so far", size, (unsigned long long)(bfree >> 20),
                 (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20), (unsigned long long)g_buf_vram_refused); }
    return 0;
}

int nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_buffer pending = {0};
    const int r = nvmtl_vk_buffer_create_body(size, host_visible, &pending);
    if (r) {
        if (pending.buf) pvkDestroyBuffer(g_dev, (VkBuffer)pending.buf, NULL);
        if (pending.mem) {
            if (pending.map) pvkUnmapMemory(g_dev, (VkDeviceMemory)pending.mem);
            pvkFreeMemory(g_dev, (VkDeviceMemory)pending.mem, NULL);
            if (!host_visible) g_budget_stale = 1;
        }
        memset(out, 0, sizeof *out);
    } else *out = pending;
    nvmtl_perf_note(r == 0 && out->pool ? NVP_BUFPOOL : NVP_BUFNEW, t0, size);
    return r;
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->size = size;
    if (host_visible == 2 && size <= NVMTL_POOL_MAX && vpool_on() && pool_buffer_create_in(1, size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (host_visible && size <= NVMTL_POOL_MAX && pool_buffer_create(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (bpark_take(size, host_visible, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (!host_visible && size >= (1u << 20) && nvmtl_vk_sparse_on() && nvmtl_vk_buffer_create_sparse(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    int mt = memtype(mr.memoryTypeBits, host_visible
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type for buffer (host_visible=%d)", host_visible); return -1; }
    if (host_visible == 2 && size > NVMTL_POOL_MAX) { int bt = bar1_memtype(mr.memoryTypeBits, mr.size); if (bt >= 0) {
        VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
        VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, mr.size, (uint32_t)bt };
        VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
        VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
        VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
        VkResult r3 = r2 == VK_SUCCESS ? pvkBindBufferMemory(g_dev, out->buf, bm, 0) : r2;
        if (r3 == VK_SUCCESS) {
            out->mem = bm; out->map = bp; out->alloc = mr.size; out->bar1 = 1; out->htype = bt + 1; g_alloc_bytes += mr.size; g_bar1_bytes += mr.size; g_buf_made++;
            { static int said; if (!said++) nvlog("vk: shared buffer of %zu bytes placed in VRAM through BAR1 (type %d)", size, bt); }
            return 0; }
        if (bp) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("vk: shared-in-VRAM REFUSED (alloc %d, map %d, bind %d) at %zu BAR bytes - system RAM for this process", r1, r2, r3, g_bar1_bytes); } }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, (uint32_t)mt };
    if (!host_visible) {
        uint64_t bbud = 0, bused = 0, bfree = 0; int bmeas = 0;
        int bgate = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
        VkResult br = bgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                            : nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem);
        if (br != VK_SUCCESS) {
            g_buf_vram_refused++;
            bpark_drain_private();
            nvlog("vk: private buffer of %zu bytes REFUSED VRAM (%s) -> %d: %llu MB free, %llu MB headroom, "
                  "heapUsage %llu of budget %llu MB (%s), %llu buffers live, %llu refused so far "
                  "- the caller places it in system memory",
                  size, bgate ? "our soft gate" : "RM refused it", br,
                  (unsigned long long)(bfree >> 20), (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20),
                  (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20),
                  bmeas ? "measured" : "estimated",
                  (unsigned long long)(g_buf_made - g_buf_gone),
                  (unsigned long long)g_buf_vram_refused);
            return -1;
        }
    } else VKCK(nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem), "vkAllocateMemory(buffer)");
    out->alloc = mr.size; out->htype = (int)mai.memoryTypeIndex + 1;
    if (!host_visible) nvmtl_vk_budget_charge(mr.size);
    VKCK(pvkBindBufferMemory(g_dev, out->buf, out->mem, 0), "vkBindBufferMemory");
    if (host_visible) { VkResult mr_ = pvkMapMemory(g_dev, out->mem, 0, VK_WHOLE_SIZE, 0, &out->map); if (mr_ != VK_SUCCESS) {
        nvlog("vk: vkMapMemory -> %d with %llu buffers live (%llu made, %llu gone), %zu bytes allocated, memory type %d", mr_,
              (unsigned long long)(g_buf_made - g_buf_gone), (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, g_alloc_bytes, mt);
        return -1; } }
    g_alloc_bytes += mr.size;
    g_buf_made++;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    { static int said[2]; if (!said[!!host_visible]) { said[!!host_visible] = 1;
        nvlog("vk: buffers (host_visible=%d) take memory type %d flags 0x%x heap %u", host_visible, mt,
              g_memp.memoryTypes[mt].propertyFlags, g_memp.memoryTypes[mt].heapIndex); } }
    return 0;
}

size_t nvmtl_vk_host_import_align(void) { return g_host_align; }
const char *nvmtl_image_ident(const void *addr, char *out, size_t n)
{
    Dl_info di;
    if (!out || !n) return "";
    snprintf(out, n, "?");
    if (!addr || !dladdr(addr, &di) || !di.dli_fbase) return out;
    const char *path = di.dli_fname ? di.dli_fname : "?";
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) { snprintf(out, n, "not-64-bit %s", path); return out; }
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds && lc->cmdsize; i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_UUID) continue;
        const uint8_t *u = ((const struct uuid_command *)lc)->uuid;
        snprintf(out, n, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X %s", u[0], u[1], u[2], u[3], u[4], u[5],
                 u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], path);
        return out;
    }
    snprintf(out, n, "no-uuid %s", path);
    return out;
}

int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    if (!g_host_import || !pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || !ptr || !size) return -1;
    if (((uintptr_t)ptr & (g_host_align - 1)) || (size & (g_host_align - 1))) {
        static int said; if (!said++) nvlog("vk: host-pointer import refused — ptr %p / size %zu are not both a multiple of %zu; that buffer is COPIED",
                                            ptr, size, g_host_align);
        return -1;
    }
    VkMemoryHostPointerPropertiesEXT mhp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, NULL, 0 };
    if (pvkGetMemoryHostPointerPropertiesEXT(g_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &mhp) != VK_SUCCESS
        || !mhp.memoryTypeBits) { nvlog("vk: this pointer reports no importable memory type"); return -1; }
    out->size = size;
    VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    if (nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf) != VK_SUCCESS) {
        nvlog("vk: vkCreateBuffer refused an external-memory buffer of %zu bytes", size); out->buf = NULL; return -1; }
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)out->buf, &mr);
    int mt = memtype(mr.memoryTypeBits & mhp.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { nvlog("vk: no host-visible memory type is both importable and valid for this buffer");
                  pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &mafi,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, size, (uint32_t)mt };
    if (nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem) != VK_SUCCESS) {
        nvlog("vk: vkAllocateMemory refused the imported host pointer %p (%zu bytes, memory type %d)", ptr, size, mt);
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; out->mem = NULL; return -1; }
    if (pvkBindBufferMemory(g_dev, (VkBuffer)out->buf, (VkDeviceMemory)out->mem, 0) != VK_SUCCESS) {
        nvlog("vk: vkBindBufferMemory refused the imported allocation");
        pvkFreeMemory(g_dev, (VkDeviceMemory)out->mem, NULL); pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL);
        out->buf = NULL; out->mem = NULL; return -1; }
    out->map = ptr; out->alloc = size; out->imported = 1; out->htype = mt + 1;
    g_alloc_bytes += size; g_buf_made++;
    { static int said; if (!said++) nvlog("vk: imported the caller's pages as device memory — %zu bytes at %p, memory type %d", size, ptr, mt); }
    return 0;
}

static pthread_key_t g_stage_key; static pthread_once_t g_stage_once = PTHREAD_ONCE_INIT;
static void nvmtl_stage_free(void *p) { nvk_buffer *b = p; nvmtl_vk_buffer_destroy(b); free(b); }
static void nvmtl_stage_key_make(void) { if (pthread_key_create(&g_stage_key, nvmtl_stage_free)) nvlog("stage: pthread_key_create FAILED"); }
static int nvmtl_vk_stage(nvk_queue *q, size_t size, nvk_buffer *out)
{
    (void)q; pthread_once(&g_stage_once, nvmtl_stage_key_make);
    nvk_buffer *s = pthread_getspecific(g_stage_key);
    if (!s) { s = calloc(1, sizeof *s); if (!s) return -1; if (pthread_setspecific(g_stage_key, s)) { free(s); nvlog("stage: pthread_setspecific FAILED"); return -1; } }
    if (s->buf && s->size >= size) { *out = *s; return 0; }
    nvmtl_vk_buffer_destroy(s); memset(s, 0, sizeof *s);
    if (nvmtl_vk_buffer_create(size, 1, s)) { memset(s, 0, sizeof *s); return -1; }
    *out = *s;
    return 0;
}

int nvmtl_vk_format_is_storage(uint32_t vkfmt)
{
    static void (*fp)(VkPhysicalDevice, VkFormat, VkFormatProperties *); static int tried;
    if (nvmtl_vk_init()) return 0;
    if (!tried) { tried = 1; fp = (void (*)(VkPhysicalDevice, VkFormat, VkFormatProperties *))pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
                  if (!fp) nvlog("vk: vkGetPhysicalDeviceFormatProperties is missing — NO texture can be a storage image"); }
    if (!fp) return 0;
    VkFormatProperties fpz; memset(&fpz, 0, sizeof fpz); fp(g_pdev, (VkFormat)vkfmt, &fpz);
    return (fpz.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
}
static int nvmtl_vk_cube_compat(uint32_t mtl_type, uint32_t w, uint32_t h, uint32_t layers)
{ return mtl_type == 3 && w == h && w <= 0x8000 && layers >= 6; }
static uint32_t nvmtl_vk_srgb_pair(uint32_t f)
{
    switch (f) {
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB;                          case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB;                      case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;              case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;              case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return 0;
    }
}
static int nvmtl_vk_srgb_extended_storage_ok(VkFormat srgb_fmt, VkFormat linear_fmt, VkImageType img_type, VkImageUsageFlags usage, VkImageCreateFlags base_flags)
{
    static PFN_vkGetPhysicalDeviceImageFormatProperties2 gif; static int tried;
    if (!tried) {
        tried = 1;
        gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        if (!gif) nvlog("vk: vkGetPhysicalDeviceImageFormatProperties2 is missing — sRGB+ShaderWrite mutable storage views disabled");
    }
    if (!gif) return 0;
    const VkFormat fmts[2] = { srgb_fmt, linear_fmt };
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2u, fmts };
    VkPhysicalDeviceImageFormatInfo2 in = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &fl, srgb_fmt,
        img_type, VK_IMAGE_TILING_OPTIMAL, usage,
        base_flags | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT };
    VkImageFormatProperties2 props = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, NULL, { { 0 } } };
    return gif(g_pdev, &in, &props) == VK_SUCCESS;
}
_Static_assert(VK_FORMAT_R8_UNORM == NVMTL_VK_FMT_R8_UNORM && VK_FORMAT_R8_SRGB == NVMTL_VK_FMT_R8_SRGB
               && VK_FORMAT_R8G8_UNORM == NVMTL_VK_FMT_R8G8_UNORM && VK_FORMAT_R8G8_SRGB == NVMTL_VK_FMT_R8G8_SRGB
               && VK_FORMAT_R8G8B8A8_UNORM == NVMTL_VK_FMT_R8G8B8A8_UNORM && VK_FORMAT_R8G8B8A8_SRGB == NVMTL_VK_FMT_R8G8B8A8_SRGB
               && VK_FORMAT_B8G8R8A8_UNORM == NVMTL_VK_FMT_B8G8R8A8_UNORM && VK_FORMAT_B8G8R8A8_SRGB == NVMTL_VK_FMT_B8G8R8A8_SRGB
               && VK_FORMAT_A8B8G8R8_UNORM_PACK32 == NVMTL_VK_FMT_A8B8G8R8_UNORM_PACK32
               && VK_FORMAT_A8B8G8R8_SRGB_PACK32 == NVMTL_VK_FMT_A8B8G8R8_SRGB_PACK32,
               "nvmtl_srgb_storage_compat.h VkFormat constants must match vulkan.h");
_Static_assert(VK_IMAGE_LAYOUT_UNDEFINED == NVMTL_VK_LAYOUT_UNDEFINED && VK_IMAGE_LAYOUT_GENERAL == NVMTL_VK_LAYOUT_GENERAL
               && VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL == NVMTL_VK_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
               && VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL == NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
               && VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL == NVMTL_VK_LAYOUT_SHADER_READ_ONLY_OPTIMAL
               && VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL == NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL
               && VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL == NVMTL_VK_LAYOUT_TRANSFER_DST_OPTIMAL
               && VK_IMAGE_LAYOUT_PREINITIALIZED == NVMTL_VK_LAYOUT_PREINITIALIZED,
               "nvmtl_srgb_storage_compat.h VkImageLayout constants must match vulkan.h");
_Static_assert(VK_IMAGE_VIEW_TYPE_1D == NVMTL_VK_VIEW_TYPE_1D && VK_IMAGE_VIEW_TYPE_2D == NVMTL_VK_VIEW_TYPE_2D
               && VK_IMAGE_VIEW_TYPE_3D == NVMTL_VK_VIEW_TYPE_3D && VK_IMAGE_VIEW_TYPE_CUBE == NVMTL_VK_VIEW_TYPE_CUBE
               && VK_IMAGE_VIEW_TYPE_1D_ARRAY == NVMTL_VK_VIEW_TYPE_1D_ARRAY && VK_IMAGE_VIEW_TYPE_2D_ARRAY == NVMTL_VK_VIEW_TYPE_2D_ARRAY
               && VK_IMAGE_VIEW_TYPE_CUBE_ARRAY == NVMTL_VK_VIEW_TYPE_CUBE_ARRAY,
               "nvmtl_srgb_storage_compat.h VkImageViewType constants must match vulkan.h");
_Static_assert(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT == NVMTL_VK_IMG_CREATE_MUTABLE_BIT,
               "nvmtl_srgb_storage_compat.h VkImageCreateFlagBits must match vulkan.h");
static int nvmtl_vk_3d_slice_ok(VkFormat fmt, VkImageUsageFlags usage)
{
    static PFN_vkGetPhysicalDeviceImageFormatProperties2 gif; static int tried;
    if (!tried) { tried = 1;
        gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        if (!gif) nvlog("vk: vkGetPhysicalDeviceImageFormatProperties2 is MISSING — no 3D texture can take a per-slice attachment view"); }
    if (!gif) return 0;
    VkPhysicalDeviceImageFormatInfo2 in = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, NULL, fmt,
        VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL, usage,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT };
    VkImageFormatProperties2 props = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
    VkResult r = gif(g_pdev, &in, &props);
    static int said;
    if (r != VK_SUCCESS && said++ < 4)
        nvlog("vk: a 3D VkFormat %u usage 0x%x cannot take 2D_ARRAY_COMPATIBLE (VkResult %d) — its depthPlane attachments stay REFUSED",
              (unsigned)fmt, (unsigned)usage, (int)r);
    return r == VK_SUCCESS;
}
static void nvmtl_vk_image_mutable(VkImageCreateInfo *ici, nvk_image *out)
{
    ici->flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_2D && ici->samples == VK_SAMPLE_COUNT_1_BIT
        && nvmtl_vk_cube_compat(out->mtl_type, ici->extent.width, ici->extent.height, ici->arrayLayers))
        ici->flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_3D && (ici->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici->format, ici->usage))
        ici->flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    out->vkflags = (uint32_t)ici->flags; out->usage = (uint32_t)ici->usage;
}
static int nvmtl_vk_view_guard(const nvk_image *img, uint32_t vkfmt, int a8, VkImageViewType vt, uint32_t levelCount,
                               VkImageViewUsageCreateInfo *uci, const char *who)
{
    const uint32_t t = img->mtl_type;
    int ok;
    switch (vt) {
        case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = t <= 1; break;
        case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
            ok = (t >= 2 && t <= 6) || t == 8
              || (t == 7 && (img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) && levelCount == 1); break;
        case VK_IMAGE_VIEW_TYPE_3D: ok = t == 7; break;
        case VK_IMAGE_VIEW_TYPE_CUBE: case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            ok = t == 5 || t == 6 || (img->vkflags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0; break;
        default: ok = 0; break;
    }
    if (!ok) { nvlog("%s: view type %d of a textureType-%u image refused (NVK asserts on it)", who, (int)vt, t); return -1; }
    if (vkfmt == img->fmt) {
        if (!nvmtl_view_must_strip_storage((img->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0, a8, nvmtl_vk_format_is_storage(vkfmt))) return 0;
        *uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
                                             (VkImageUsageFlags)((img->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT)
                                                 | ((img->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0)) };
        return 1;
    }
    if (!(img->vkflags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        nvlog("%s: view format %u of a format-%u image that is not mutable (depth / buffer texture) refused", who, vkfmt, img->fmt); return -1; }
    if (img->vpair && vkfmt != img->vpair) {
        nvlog("%s: view format %u of a buffer texture (format %u) refused - its image lists only its sRGB/linear pair %u", who, vkfmt, img->fmt, img->vpair); return -1; }
    uint32_t bw = 1, bh = 1, bb = 0;
    if (img->bw > 1 && !nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb) && levelCount != 1) {
        nvlog("%s: uncompressed view of a block-compressed image over %u levels refused (NVK allows 1)", who, levelCount); return -1; }
    if (!nvmtl_view_must_strip_storage((img->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0, a8, nvmtl_vk_format_is_storage(vkfmt))) return 0;
    *uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
                                         (VkImageUsageFlags)((img->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT)
                                             | ((img->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0)) };
    return 1;
}
static uint32_t nvmtl_spirv_stex_hi(const void *p, size_t n)
{
    /* Descriptor arrays: OpTypeArray(OpTypeImage, 128) at Binding 480 reaches
     * slot 607, not just 480. The pure-C helper decodes OpTypeArray so every
     * spanned storage-texture descriptor is written before the set is bound. */
    return nvmtl_spirv_stex_hi_impl(p, n);
}
int nvmtl_vk_image_create_mips(uint32_t w, uint32_t h, int bgra, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex(w, h, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 4, 0, mips, out);
}
int nvmtl_vk_image_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex2(w, h, vkfmt, bpp, a8, mips, 0, out);
}
int nvmtl_vk_image_create_ex2(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, nvk_image *out)
{
    return nvmtl_vk_image_create_typed(w, h, vkfmt, bpp, a8, mips, storage, 2, 1, out);
}
uint64_t nvmtl_vk_vram_bytes(void)
{
    uint64_t best = 0;
    for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
        if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) best = g_memp.memoryHeaps[i].size;
    return best;
}
void nvmtl_vk_mem_split(uint64_t *vram, uint64_t *sys) { if (vram) *vram = g_vram_bytes; if (sys) *sys = g_sys_bytes; }
static int nvmtl_vk_vram_budget_raw(uint64_t *budget, uint64_t *used, uint64_t *fallback_budget)
{
    static uint64_t cb, cu, fb, when; static int measured;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (!when || g_budget_stale || now - when > 50000000ull) {
        g_budget_stale = 0;
        uint32_t heap = 0; uint64_t best = 0;
        for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
            if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) { best = g_memp.memoryHeaps[i].size; heap = i; }
        measured = 0; cb = best / 10ull * 7ull; fb = cb; cu = g_vram_bytes;
        if (g_budget_ext && pvkGetPhysicalDeviceMemoryProperties2) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT b = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT, NULL, { 0 }, { 0 } };
            VkPhysicalDeviceMemoryProperties2 mp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b, { 0 } };
            pvkGetPhysicalDeviceMemoryProperties2(g_pdev, &mp);
            if (b.heapBudget[heap]) { cb = b.heapBudget[heap]; cu = b.heapUsage[heap]; measured = 1; }
        }
        when = now;
        g_budget_delta = 0;
    }
    if (budget) *budget = cb;
    if (used) *used = cu;
    if (fallback_budget) *fallback_budget = fb;
    return measured;
}
static int nvmtl_vk_vram_budget(uint64_t *budget, uint64_t *used)
{
    uint64_t cb = 0, cu = 0, fb = 0;
    const int measured = nvmtl_vk_vram_budget_raw(&cb, &cu, &fb);
    nvmtl_res2_accounting_in in = {
        .card_bytes = nvmtl_vk_vram_bytes(),
        .budget_bytes = cb,
        .used_bytes = cu,
        .our_vram_bytes = g_vram_bytes,
        .pending_delta_bytes = 0,
        .fallback_budget_bytes = fb,
        .fallback_used_bytes = g_vram_bytes,
        .measured = measured,
    };
    nvmtl_res2_accounting_out acct;
    nvmtl_res2_guard_account(&in, NVMTL_VRAM_HEADROOM, &acct);
    if (budget) *budget = acct.budget_bytes;
    if (used) *used = acct.used_bytes;
    return acct.measured;
}
static void nvmtl_vk_vram_account(uint64_t want, nvmtl_res2_accounting_out *acct)
{
    uint64_t cb = 0, cu = 0, fb = 0;
    const int measured = nvmtl_vk_vram_budget_raw(&cb, &cu, &fb);
    nvmtl_res2_accounting_in in = {
        .card_bytes = nvmtl_vk_vram_bytes(),
        .budget_bytes = cb,
        .used_bytes = cu,
        .our_vram_bytes = g_vram_bytes,
        .pending_delta_bytes = g_budget_delta,
        .fallback_budget_bytes = fb,
        .fallback_used_bytes = g_vram_bytes,
        .measured = measured,
    };
    (void)want;
    nvmtl_res2_guard_account(&in, NVMTL_VRAM_HEADROOM, acct);
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);
uint64_t (*nvmtl_reclaim_hook)(uint64_t need);
void (*nvmtl_res2_pressure_hook)(uint64_t want);
uint64_t (*nvmtl_res2_evict_hook)(uint64_t want);
static uint64_t g_res2_evict_calls, g_res2_evict_won;
static int nvmtl_res2_evict_off(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("NVMTL_NO_RES2_EVICT"); off = (e && *e && *e != '0') ? 1 : 0; }
    return off;
}
static __thread int t_in_reclaim;
static uint64_t g_res1_calls, g_res1_credit, g_res1_seen_free, g_res1_admit;
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    uint64_t fv = 0, bd = 0, us = 0; int ms = 0;
    int gate = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
    if (fv > g_res1_seen_free) { uint64_t up = fv - g_res1_seen_free; g_res1_credit = g_res1_credit > up ? g_res1_credit - up : 0; }
    g_res1_seen_free = fv;
    if (gate && nvmtl_reclaim_hook && !t_in_reclaim) {
        uint64_t need = want + NVMTL_VRAM_HEADROOM > fv + g_res1_credit ? want + NVMTL_VRAM_HEADROOM - fv - g_res1_credit : 0;
        if (need) {
            t_in_reclaim = 1; g_res1_calls++;
            g_res1_credit += nvmtl_reclaim_hook(need);
            t_in_reclaim = 0;
        }
        if (ms && want + NVMTL_VRAM_HEADROOM <= fv + g_res1_credit) {
            g_res1_credit = g_res1_credit > want ? g_res1_credit - want : 0; g_res1_admit++; gate = 0;
            { static unsigned said; if (said++ < 8 || said % 1000 == 0)
                nvlog("residency (res1): %llu MB admitted to VRAM on purged bytes RM has not shown yet (free %llu MB, credit left %llu MB, %llu admitted)",
                      (unsigned long long)(want >> 20), (unsigned long long)(fv >> 20), (unsigned long long)(g_res1_credit >> 20),
                      (unsigned long long)g_res1_admit); }
        }
    }
    if (gate && nvmtl_res2_pressure_hook && !t_in_reclaim) nvmtl_res2_pressure_hook(want);
    if (gate && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(want);
        t_in_reclaim = 0;
        if (freed) {
            g_budget_stale = 1;
            const int g2 = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
            if (!g2) { gate = 0; g_res2_evict_won++;
                { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                    nvlog("residency (res2): evicted %llu MB on the allocating thread and ADMITTED a %llu MB "
                          "resource to VRAM (free now %llu MB; Apple's order - the newest wins the card; %llu admitted)",
                          (unsigned long long)(freed >> 20), (unsigned long long)(want >> 20),
                          (unsigned long long)(fv >> 20), (unsigned long long)g_res2_evict_won); } }
            g_res2_evict_calls++;
        }
    }
    if (freev_out) *freev_out = fv;
    if (bud_out) *bud_out = bd;
    if (used_out) *used_out = us;
    if (measured_out) *measured_out = ms;
    return gate;
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    nvmtl_res2_accounting_out acct;
    nvmtl_vk_vram_account(want, &acct);
    if (freev_out) *freev_out = acct.free_bytes;
    if (bud_out) *bud_out = acct.budget_bytes;
    if (used_out) *used_out = acct.used_bytes;
    if (measured_out) *measured_out = acct.measured;
    return nvmtl_res2_guard_gate(&acct, want);
}
uint64_t nvmtl_vk_working_set(void)
{
    uint64_t b = 0, u = 0; if (nvmtl_vk_init()) return 2ull << 30;
    { static int res2 = -1; if (res2 < 0) { const char *e = getenv("NVMTL_NO_RES2"), *w = getenv("NVMTL_RES2_WS");
          res2 = !(w && w[0] == '0') && g_sparse && !(e && e[0] == '1'); }
      if (res2 && nvmtl_vk_vram_bytes()) return nvmtl_vk_vram_bytes(); }
    nvmtl_vk_vram_budget(&b, &u);
    static long long ovr = -2; if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_WS_NONIMAGE_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    uint64_t nonimg = ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_NONIMAGE;
    if (u > g_vram_bytes && u - g_vram_bytes > nonimg) nonimg = u - g_vram_bytes;
    uint64_t reserve = nvmtl_vk_vram_headroom() + nonimg;
    uint64_t room = b > reserve ? b - reserve : 0;
    { static long long pct = -2; if (pct == -2) { const char *e = getenv("NVMTL_WS_FILL_PCT"); pct = (e && *e) ? atoll(e) : 92;
          if (pct < 50 || pct > 100) pct = 92; }
      room = room / 100 * (uint64_t)pct; }
    return room > (1ull << 30) ? room : (1ull << 30);
}
unsigned long long nvmtl_tex_objs_live(void);
unsigned long long nvmtl_tex_objs_released(void);
static void nvmtl_vk_image_census(void)
{
    if ((g_img_made & 0xFFF) == 0)
    { uint64_t bud = 0, used = 0; int m = nvmtl_vk_vram_budget(&bud, &used);
        nvlog("image accounting: VRAM images asked %llu MB, 64K-aligned %llu MB (+%llu waste); system images %llu -> %llu MB; all our allocations %llu MB (BAR1 %llu MB); NVK charges heap0 %llu MB -> NON-IMAGE %llu MB",
              (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_img_align >> 20),
              (unsigned long long)((g_img_align > g_vram_bytes ? g_img_align - g_vram_bytes : 0) >> 20),
              (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)(g_sys_align >> 20),
              (unsigned long long)(((uint64_t)g_alloc_bytes) >> 20), (unsigned long long)(g_bar1_bytes >> 20),
              (unsigned long long)(used >> 20),
              (unsigned long long)((used > g_img_align ? used - g_img_align : 0) >> 20));
        nvlog("image census: %llu made, %llu gone, %llu live; VRAM %llu MB, system memory %llu MB (%llu spilled); card %llu MB; budget %llu MB used %llu MB (%s); MTLTexture objects %llu live, %llu released",
              (unsigned long long)g_img_made, (unsigned long long)g_img_gone, (unsigned long long)(g_img_made - g_img_gone),
              (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)g_spilled,
              (unsigned long long)(nvmtl_vk_vram_bytes() >> 20), (unsigned long long)(bud >> 20), (unsigned long long)(used >> 20), m ? "measured" : "estimated",
              nvmtl_tex_objs_live(), nvmtl_tex_objs_released()); }
}
static VkResult nvmtl_vk_alloc_image_mem(const VkMemoryRequirements *mr, VkDeviceMemory *mem, uint32_t *sysmem, const char *what)
{
    *sysmem = 0;
    int mt = memtype(mr->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no device-local memory type for the %s image", what); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr->size, (uint32_t)mt };
    uint64_t bud = 0, used = 0, freev = 0; int measured = 0;
    int gate = nvmtl_vk_vram_wall(mr->size, &freev, &bud, &used, &measured);
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!gate) r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
    else nvlog("vk: soft VRAM gate: %llu MB free on the card, this %s image wants %llu MB + %llu MB headroom -> SYSTEM MEMORY (heapUsage %llu of budget %llu MB, %s)",
               (unsigned long long)(freev >> 20), what, (unsigned long long)(mr->size >> 20),
               (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20), (unsigned long long)(used >> 20),
               (unsigned long long)(bud >> 20), measured ? "measured" : "estimated");
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(mr->size | (1ull << 63));
        t_in_reclaim = 0;
        if (freed) {
            mai.memoryTypeIndex = (uint32_t)mt;
            r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
            g_res2_evict_calls++; if (r == VK_SUCCESS) g_res2_evict_won++;
            { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                nvlog("residency (res2): evicted %llu MB on the allocating thread for a %llu MB %s image -> %s "
                      "(%llu of %llu retries won the card)",
                      (unsigned long long)(freed >> 20), (unsigned long long)(mr->size >> 20), what,
                      r == VK_SUCCESS ? "VRAM" : "still system memory",
                      (unsigned long long)g_res2_evict_won, (unsigned long long)g_res2_evict_calls); }
        }
    }
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        int mt2 = -1;
        for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
            if ((mr->memoryTypeBits & (1u << i)) && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt2 = (int)i; break; }
        if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r = pvkAllocateMemory(g_dev, &mai, NULL, mem); if (r == VK_SUCCESS) *sysmem = 1; }
        if (r == VK_SUCCESS) { g_spilled++;
            if (nvmtl_purge_report_hook) nvmtl_purge_report_hook(what);
            nvlog("vk: %s image SPILLED to system memory (%s): images hold %llu MB VRAM + %llu MB system, heapUsage %llu MB, %llu MB free, %llu spilled so far",
                  what, gate ? "our soft gate" : "RM refused it",
                  (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20),
                  (unsigned long long)(used >> 20), (unsigned long long)(freev >> 20),
                  (unsigned long long)g_spilled); }
        else nvlog("vk: %s image: VRAM full and no system-memory type takes it (bits 0x%x) -> %d", what, mr->memoryTypeBits, r);
    }
    return r;
}
static VkResult nvmtl_alloc_opaque_image_mem(const VkMemoryRequirements *mr, void **out, uint32_t *sysmem, const char *what)
{
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = nvmtl_vk_alloc_image_mem(mr, &memory, sysmem, what);
    if (result == VK_SUCCESS) {
        *out = memory;
        if (!*sysmem) nvmtl_vk_budget_charge(mr->size);
    }
    return result;
}
/* NVMTL_PHOENIX_COLOR_GTT=1: on Phoenix (Vulkan device id 0x1900, AMD vendor) allocate 2-D colour images of the
   formats below in a host-visible, host-coherent, NON device-local memory type instead of the usual one.
   Off unless the variable is exactly "1". */
static int nvmtl_phoenix_color_gtt(uint32_t format, uint32_t type)
{
    if (g_device_id != 0x1900 || nvmtl_vk_vendor() != 0x1002 || type != 2 ||
        (format != VK_FORMAT_B8G8R8A8_UNORM && format != VK_FORMAT_B8G8R8A8_SRGB &&
         format != VK_FORMAT_R8_UNORM && format != VK_FORMAT_R16G16B16A16_SFLOAT)) return 0;
    const char *mode = getenv("NVMTL_PHOENIX_COLOR_GTT");
    return mode && !strcmp(mode, "1");
}
static VkResult nvmtl_alloc_phoenix_color_gtt(const VkMemoryRequirements *mr, nvk_image *image)
{
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const int type = memtype(mr->memoryTypeBits, coherent);
    if (type < 0 || (g_memp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr->size, (uint32_t)type };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const VkResult result = pvkAllocateMemory(g_dev, &info, NULL, &memory);
    if (result == VK_SUCCESS) {
        image->mem = memory;
        image->sysmem = 1;
        nvlog("vk: Phoenix color image format %u uses system memory type %d (NVMTL_PHOENIX_COLOR_GTT=1)", image->fmt, type);
    }
    return result;
}
static void nvmtl_failed_image(nvk_image *image)
{
    if (image->storage_view) pvkDestroyImageView(g_dev, (VkImageView)image->storage_view, NULL);
    if (image->view) pvkDestroyImageView(g_dev, (VkImageView)image->view, NULL);
    if (image->img) pvkDestroyImage(g_dev, (VkImage)image->img, NULL);
    if (image->mem && !image->placed) {
        pvkFreeMemory(g_dev, (VkDeviceMemory)image->mem, NULL);

        if (!image->sysmem) g_budget_stale = 1;
    }
    memset(image, 0, sizeof *image);
}
static void nvmtl_commit_image(nvk_image *image)
{
    if (image->mem && !image->placed) {
        uint64_t aligned = (image->alloc + 65535ull) & ~65535ull;
        g_alloc_bytes += image->alloc;
        if (image->sysmem) { g_sys_bytes += image->alloc; g_sys_align += aligned; }
        else { g_vram_bytes += image->alloc; g_img_align += aligned; }
    }
    g_img_made++;
    nvmtl_vk_image_census();
}

static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out);
int nvmtl_vk_image_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out)
{
    return nvmtl_vk_image_create_ms_full(w, h, vkfmt, bpp, samples, 4, 1, out);
}
int nvmtl_vk_image_create_ms_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_ms_lifetime_body(w, h, vkfmt, bpp, samples, mtl_type, layers, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    if (!w || !h || !layers || (mtl_type != 4 && mtl_type != 8) || (mtl_type == 4 && layers != 1)) return -1;
    if (samples != 2 && samples != 4 && samples != 8) { nvlog("image_create: sampleCount %u is not carried (2, 4, 8)", samples); return -1; }
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4; out->mtl_type = mtl_type; out->layers = layers; out->samples = samples;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt, { w, h, 1 }, 1, layers,
        (VkSampleCountFlagBits)samples, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(ms)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "multisample"), "vkAllocateMemory(ms)");
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(ms)");
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)vkfmt,
        { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(ms)");
    nvlog("image_create: %ux%u %u-sample colour target", w, h, samples);
    return 0;
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out);
int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->mtl_type = mtl_type; out->layers = layers;
    int compressed = 0;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; compressed = 1; } }
    const VkImageType imgType = mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    const VkImageCreateFlags baseFlags = (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    const VkImageUsageFlags baseUsage = (compressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const int directSt = (!a8 && !compressed && storage) ? nvmtl_vk_format_is_storage(vkfmt) : 0;
    const uint32_t srgbTwin = (!directSt && !a8 && !compressed && storage) ? nvmtl_srgb_linear_twin(vkfmt) : 0u;
    const int twinSt = srgbTwin ? nvmtl_vk_format_is_storage(srgbTwin) : 0;
    const int extSt = (srgbTwin && twinSt)
        ? nvmtl_vk_srgb_extended_storage_ok(fmt, (VkFormat)srgbTwin, imgType, baseUsage | VK_IMAGE_USAGE_STORAGE_BIT, baseFlags)
        : 0;
    nvmtl_srgb_storage_plan stPlan;
    nvmtl_srgb_storage_decide(vkfmt, storage, a8, compressed, 1u, 0, directSt, twinSt, extSt, &stPlan);
    storage = stPlan.enable_storage;
    out->storage = storage ? 1u : 0u;
    VkFormat fmtList[2] = { (VkFormat)stPlan.format_list[0], (VkFormat)stPlan.format_list[1] };
    VkImageFormatListCreateInfo flci = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2u, fmtList };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, stPlan.needs_format_list ? &flci : NULL,
        baseFlags | (stPlan.needs_extended_usage ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0), imgType,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        baseUsage | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    if (stPlan.needs_format_list) out->vpair = stPlan.storage_view_fmt;
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (nvmtl_phoenix_color_gtt(vkfmt, mtl_type)) {
        VKCK(nvmtl_alloc_phoenix_color_gtt(&mr, out), "vkAllocateMemory(Phoenix color image system memory)");
    } else {
        VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "colour"), "vkAllocateMemory(image)");
    }
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory");
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewUsageCreateInfo primaryUci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
        (VkImageUsageFlags)((out->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT)
            | ((out->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0)) };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, stPlan.primary_view_strip_storage ? &primaryUci : NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView");
    if (stPlan.needs_separate_storage_view) {
        VkImageViewUsageCreateInfo storageUci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
        VkImageViewCreateInfo svci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &storageUci, 0, out->img, viewType,
            (VkFormat)stPlan.storage_view_fmt, { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
        VKCK(nvmtl_opaque_CreateImageView(g_dev, &svci, NULL, &out->storage_view), "vkCreateImageView(srgb storage)");
    }

    return 0;
}
#include <sys/sysctl.h>
/* A GPU with no display of its own (laptops whose screen is on the Intel or AMD GPU; the kernel sets
   debug.nvaccel_headless) hands frames to that GPU's WindowServer, which reads an IOSurface from system memory and
   cannot page our VRAM copy off. Apple's two-GPU Macs copy the discrete GPU's frames the same way. So on such a GPU,
   IOSurface textures are private per process and copied out after every GPU write. */
static int nvmtl_gpu_headless(void)
{
    static int h = -1;
    /* AMD/Intel (NMXAccel): WindowServer draws into NMXGPU's framebuffer, so this device is always an app-only GPU */
    if (h < 0 && nvmtl_vk_vendor() != 0x10de) { h = 1; nvlog("AMD/Intel GPU: IOSurfaces are copied out to system memory"); }
    if (h < 0) { int v = 0; size_t n = sizeof v; h = sysctlbyname("debug.nvaccel_headless", &v, &n, NULL, 0) == 0 && v;
                 if (h) nvlog("headless GPU: the display belongs to another GPU - IOSurfaces are copied out to system memory"); }
    return h;
}
int nvmtl_vk_surface_share_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_SHARE");
        on = pnvk_stage_import && g_extfd && g_linmod && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("item 7: IOSurface textures %s (NVK import %s, VK_KHR_external_memory_fd %s, DRM linear %s, NVMTL_NO_SURFACE_SHARE=%s)",
              on ? "live in the surface's family VRAM (one per surface, every process)" : "private per process (copies)",
              pnvk_stage_import ? "present" : "ABSENT", g_extfd ? "present" : "ABSENT", g_linmod ? "present" : "ABSENT", e ?: "unset");
    }
    return on;
}
static int nvmtl_vk_surface_mark_newest(uint32_t surfaceID, uint32_t plane, uint32_t flags)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_PAGEOFF");
        on = pnvk_surface_dirty && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("after a GPU write, IOSurface VRAM is %s (NVK dirty export %s, NVMTL_NO_SURFACE_PAGEOFF=%s)",
              on ? "marked newest; a CPU lock / the display pipe pages it off (Apple's page-off)" : "copied out eagerly (old)",
              pnvk_surface_dirty ? "present" : "ABSENT", e ?: "unset");
    }
    if (!on || !g_dev) return -1;
    uint32_t st = pnvk_surface_dirty(g_dev, surfaceID, plane | flags);
    if (st == 0x80000007u) return 1;    /* NVRM_SS_BUSY: a try that found the accelerator lock taken */
    if (st) { static unsigned n; if (n++ < 8 || n % 2000 == 0) nvlog("surface %u dirty refused (%#x) - copy-out (%u so far)", surfaceID, st, n); }
    return st ? -1 : 0;
}
int nvmtl_vk_surface_dirty(uint32_t surfaceID, uint32_t plane) { return nvmtl_vk_surface_mark_newest(surfaceID, plane, 0); }
/* the same mark, given up instead of waiting when the accelerator lock is taken (NVRM_SS_PLANE_TRYLOCK; only an NVAccel
   that publishes NVAccelSurfaceWait is asked): 0 marked, 1 the lock was taken, -1 refused */
int nvmtl_vk_surface_dirty_try(uint32_t surfaceID, uint32_t plane) { return nvmtl_vk_surface_mark_newest(surfaceID, plane, 0x40000000u); }
// Without NVK the mark goes through NMXAccel ('N48N', sandbox-safe IOAccelerator proxy) first,
// falling back to PhxBringup only when NMXAccel is absent; an older kext refuses the selector and
// WindowServer keeps waiting for its composites itself.
static io_connect_t g_phx_mark_conn;
static pthread_once_t g_phx_mark_once = PTHREAD_ONCE_INIT;
static void nvmtl_phx_mark_open(void)
{
    static const char *const kServices[] = { "NMXAccel", "PhxBringup" };
    for (size_t i = 0; i < sizeof(kServices) / sizeof(kServices[0]); i++) {
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kServices[i]));
        if (!s) continue;
        kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0x4E34384Eu, &g_phx_mark_conn);
        IOObjectRelease(s);
        if (kr == KERN_SUCCESS && g_phx_mark_conn) return;
        g_phx_mark_conn = 0;
        // NMXAccel is present: never fall through to a direct PhxBringup open (a doomed
        // iokit-open-user-client IOAccelPhxNativeClient that the sandbox denies -- e.g.
        // kIOReturnNotPermitted -- in VTDecoderXPCService / WebKit.GPU). Fall back to PhxBringup
        // only when NMXAccel is absent.
        if (i == 0) return;
    }
}
// WindowServer completion mark (NVAccel nvSurfGpuEscape), on NVK's surface escape or PhxBringup's: 0 = the kernel took it
uint32_t nvmtl_vk_surface_gpu_mark(uint32_t surfaceID, int pending)
{
    if (pnvk_surface_dirty && g_dev) return pnvk_surface_dirty(g_dev, surfaceID, 0x80000000u | (pending ? 1u : 0u));
    pthread_once(&g_phx_mark_once, nvmtl_phx_mark_open);
    if (!g_phx_mark_conn) return 0x80000002u;
    uint64_t in[2] = { surfaceID, pending ? 1u : 0u }, out = 0x80000002u; uint32_t n = 1;
    if (IOConnectCallScalarMethod(g_phx_mark_conn, 22, in, 2, &out, &n) != KERN_SUCCESS) return 0x80000002u;
    /* The kernel took the completion mark for a real surface: the GPU's writes to it are done. Hand the produced
     * version to the shared service, naming the RADV submit this process actually made. A refusal is silent and
     * changes nothing -- the mark (the old path) has already been delivered. surfaceID 0 is the probe call. */
    if (surfaceID && !pending && (uint32_t)out == 0) nvmtl_surf_share_arm(surfaceID);
    return (uint32_t)out;
}
/* 1 when NVAccel/NMXAccel publishes NVAccelSurfaceWait: its page-off waits for a surface WindowServer's GPU is still
 * writing. This tree's accelerator is NMXAccel (src/phxaccel/accel/nmx_accel_names.h); NVAccel keeps older packages
 * working. NVMTL_NO_WS_EARLY_MARK=1 forces the legacy ordering (marks released at command-buffer end). */
int nvmtl_vk_accel_surface_wait(void)
{
    const char *opt_out = getenv("NVMTL_NO_WS_EARLY_MARK");
    if (opt_out && opt_out[0] == '1') return 0;
    static const char *const classes[] = { "NVAccel", "NMXAccel" };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(classes[i]));
        if (!s) continue;
        CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR("NVAccelSurfaceWait"), kCFAllocatorDefault, 0);
        int on = 0;
        if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &on);
        if (v) CFRelease(v);
        IOObjectRelease(s);
        if (nvmtl_accel_surface_wait_match(classes[i], 1, on, opt_out)) return 1;
    }
    return 0;
}
int nvmtl_vk_surface_vram(uint32_t surfaceID, uint32_t plane, size_t need, nvk_buffer *out)
{
    memset(out, 0, sizeof *out);
    if (!nvmtl_vk_surface_share_on() || !need) return -1;
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    int mt = memtype(all, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) return -1;
    nvmtl_vram_rec r = { 3, surfaceID, plane, 0, (uint64_t)need };
    VkImportMemoryFdInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                    open("/dev/null", O_RDONLY | O_CLOEXEC) };
    if (imp.fd < 0) return -1;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, need, (uint32_t)mt };
    VkDeviceMemory m = VK_NULL_HANDLE;
    pnvk_stage_import(&r);
    VkResult vr = pvkAllocateMemory(g_dev, &mai, NULL, &m);
    pnvk_stage_import(NULL);
    if (vr != VK_SUCCESS) {
        close(imp.fd);
        static unsigned n; if (n++ < 8 || n % 1000 == 0)
            nvlog("item 7: surface %u plane %u: family VRAM import refused (%d) - private image + copies (%u so far)", surfaceID, plane, (int)vr, n);
        return -1;
    }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, need,
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS || pvkBindBufferMemory(g_dev, b, m, 0) != VK_SUCCESS) {
        if (b) pvkDestroyBuffer(g_dev, b, NULL);
        pvkFreeMemory(g_dev, m, NULL);
        nvlog("item 7: surface %u: a buffer over the imported VRAM was refused - private", surfaceID);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = need; out->alloc = 0; out->imported = 1;
    g_buf_made++;
    return 0;
}
int nvmtl_vk_image_create_fmt(uint32_t w, uint32_t h, int bgra, nvk_image *out) { return nvmtl_vk_image_create_mips(w, h, bgra, 1, out); }

int nvmtl_vk_image_create(uint32_t w, uint32_t h, nvk_image *out) { return nvmtl_vk_image_create_fmt(w, h, 0, out); }

#define NVMTL_NBUF   32
#define NVMTL_NTEX   128
#define NVMTL_NSAMP  32
#define NVMTL_ADDRESS_BINDING (NVMTL_NBUF + NVMTL_NTEX + NVMTL_NSAMP)
#define NVMTL_ADDRESS_BINDING_NUMBER 640
#define NVMTL_BINDING_NUMBER(i) ((i) == NVMTL_ADDRESS_BINDING ? NVMTL_ADDRESS_BINDING_NUMBER : \
                                 (i) >= NVMTL_STEX_BASE ? NVMTL_STEX_BINDING_NUMBER + ((i) - NVMTL_STEX_BASE) : (i))
#define NVMTL_SSBO_ALIGN 16
#define NVMTL_NSTEX 128
#define NVMTL_STEX_BASE (NVMTL_ADDRESS_BINDING + 1)
#define NVMTL_STEX_BINDING_NUMBER 480
#define NVMTL_NBIND (NVMTL_STEX_BASE + NVMTL_NSTEX)
#define NVMTL_BIND_WORDS ((NVMTL_NBIND + 63) / 64)
#define NVMTL_DISPATCH_PC_BYTES 48
_Static_assert(NVMTL_STEX_BINDING_NUMBER == 480 && NVMTL_NSTEX == 128, "nvmtl_spirv_stex_hi() scans for this band by value");
_Static_assert(NVMTL_BIND_WORDS * 64 >= NVMTL_NBIND, "nvmtl_bindtable::chg must hold every binding index");
_Static_assert(NVMTL_STEX_BASE <= 256, "nvmtl_bindtable::lastw[4] covers every pre-storage binding");
_Static_assert(NVMTL_BIND_WORDS == NVMTL_SD_BIND_WORDS && NVMTL_NBUF == NVMTL_SD_NBUF && NVMTL_NTEX == NVMTL_SD_NTEX
               && NVMTL_NSAMP == NVMTL_SD_NSAMP && NVMTL_ADDRESS_BINDING == NVMTL_SD_ADDRESS_BINDING
               && NVMTL_STEX_BASE == NVMTL_SD_STEX_BASE && NVMTL_NSTEX == NVMTL_SD_NSTEX,
               "nvmtl_spirv_desc.h must describe the same bands as nvmtl_vk.c");

#define NVMTL_MAX_SETS 4096
int nvmtl_vk_dual_src(void) { return g_dual; }
int nvmtl_spirv_has_index1(const void *p, size_t n)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) return 0;
        if (op == 71 && wc == 4 && w[i + 2] == 32 && w[i + 3] == 1) return 1;
        i += wc;
    }
    return 0;
}
static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 1;
    const uint32_t bound = w[3];
    uint8_t *heap = bound && bound < (1u << 24) ? (uint8_t *)calloc(bound, 1) : NULL;
    for (size_t i = 5; heap && i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 34 && w[i + 3] == 2 && w[i + 1] < bound) heap[w[i + 1]] = 1;
        i += wc;
    }
    int ok = 1;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t id = w[i + 1], b = w[i + 3];
            int inheap = heap && id < bound && heap[id];
            if (!inheap && !(b < NVMTL_ADDRESS_BINDING || b == NVMTL_ADDRESS_BINDING_NUMBER ||
                             (b >= NVMTL_STEX_BINDING_NUMBER && b < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX))) {
                const char *band = b >= 192 && b < 200 ? "[[color(n)]] framebuffer fetch (programmable blending)"
                                 : b >= 200 && b < 480 ? "imageblock / tile memory" : "no band this driver builds";
                static _Atomic int said;
                if (said++ < 8)
                    nvlog("vk: %s declares descriptor binding %u — %s, a band this device's set layout does not have; built "
                          "(a read that survives constant folding still stops in NVK's descriptor lowering)", what, b, band);
                break;
            }
        }
        i += wc;
    }
    free(heap);
    return ok;
}
/* Backported from NullMoth 18ba05f38b5eadea8b5ae05834bb51c61fb4c5c3.
 * Keep the baseline binding rules and legacy masks for NVMTL_DESC_MASK=0. */
static int nvmtl_desc_mask_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_DESC_MASK"); on = !(e && e[0] == '0');
        nvlog("descriptor masks without the framebuffer-fetch set %s (NVMTL_DESC_MASK=%s)", on ? "on" : "off", e ? e : "unset"); }
    return on;
}
static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch);
static int nvmtl_spirv_bmask(const void *p, size_t n, uint64_t out[4])
{ return nvmtl_spirv_bmask_x(p, n, out, 0); }
/* Set 3 framebuffer-fetch descriptors, like the set 2 heap, are bound separately.
 * Descriptor arrays: OpTypeArray(OpTypeImage, 128) at Binding 96 covers the
 * sampled band 96..159, not just 96. The pure-C helper sets every spanned bit
 * and never bleeds into the sampler band 160..191. */
static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch)
{
    return nvmtl_spirv_bmask_x_impl(p, n, out, skip_fetch);
}
#define NVMTL_EMB_KEYMAX 480
static int nvmtl_dirty_only_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_DIRTYONLY"); on = !(e && *e && *e != '0');
        nvlog("vk: dirty-only bindings %s (NVMTL_NO_DIRTYONLY=%s)", on ? "ON - unchanged descriptors are copied, unchanged argument-buffer tables skipped" : "OFF", e ? e : "unset"); }
    return on;
}
typedef struct { nvmtl_slot s[2][NVMTL_NBIND];
                 uint8_t dirty[2]; VkDescriptorSet last[2]; unsigned last_idx[2]; uint32_t last_hi[2]; uint64_t lastw[2][4];
                 uint64_t chg[2][NVMTL_BIND_WORDS]; uint64_t texgen[2]; const void *emb_fn[2]; uint64_t emb_gen[2]; uint32_t emb_n[2];
                 uint64_t emb_key[2][NVMTL_EMB_KEYMAX];
                 uint32_t lastdyn[2]; void *lasttab[2];
                 uint64_t lasttb[2][4];   /* the texel-buffer mask the last set was written with */
                 uint8_t last_stex_dim[2][NVMTL_NSTEX]; } nvmtl_bindtable;

static VkDescriptorSetLayout g_setLayout;
#define NVMTL_MAX_POOLS 64
static VkDescriptorPool      g_descPools[NVMTL_MAX_POOLS];
static unsigned              g_ndescPools;
static pthread_mutex_t       g_desc_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned              g_peak_sets, g_peak_fbs;
static nvk_buffer            g_dummyBuf;
static nvk_image             g_dummyImg;
#define NVMTL_BINDLESS_SLOTS      131072
#define NVMTL_BINDLESS_QUARANTINE 1024
#define NVMTL_BINDLESS_SAMPLER_SLOTS 2048   /* the translator's reflect::BINDLESS_SAMPLER_SLOTS; slot 0 stays the dummy */
static VkDescriptorSetLayout g_heapLayout; static VkDescriptorPool g_heapPool; static VkDescriptorSet g_heapSet;
static int g_heap_sampler_binding;   /* 1 = binding 1 holds samplers (NVMTL_ARGBUF_SAMPLERS=1) */
static pthread_mutex_t g_heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_heap_next = 1;
static uint32_t g_heap_fifo[NVMTL_BINDLESS_SLOTS]; static uint32_t g_heap_fifo_head, g_heap_fifo_n, g_heap_live;

static nvk_image             g_dummyStex;
static nvk_image             g_dummyStexPool[NVMTL_DUMMY_BACKING_COUNT];
static void                 *g_dummyStexViews[NVMTL_STEX_DIM_COUNT];
static VkSampler             g_dummySampler;

#define NVMTL_SAMPLER_INTERN_CAP 4096u
#define NVMTL_SAMPLER_INTERN_BUCKETS 8192u
typedef struct { uint32_t words[16]; } nvmtl_sampler_key;
typedef struct {
    nvmtl_sampler_key key;
    VkSampler handle;
    uint64_t refs;
    uint32_t state_next, handle_next;
} nvmtl_sampler_intern_entry;
static nvmtl_sampler_intern_entry g_sampler_entries[NVMTL_SAMPLER_INTERN_CAP + 1];
static uint32_t g_sampler_state_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_handle_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_intern_next = 1, g_sampler_intern_free, g_sampler_intern_live;
static pthread_mutex_t g_sampler_intern_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t nvmtl_sampler_float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static int nvmtl_sampler_make_key(const VkSamplerCreateInfo *s, nvmtl_sampler_key *key)
{

    if (!s || s->sType != VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO || s->pNext)
        return -1;
    *key = (nvmtl_sampler_key){{
        s->flags, s->magFilter, s->minFilter, s->mipmapMode,
        s->addressModeU, s->addressModeV, s->addressModeW,
        nvmtl_sampler_float_bits(s->mipLodBias), s->anisotropyEnable,
        nvmtl_sampler_float_bits(s->maxAnisotropy), s->compareEnable,
        s->compareOp, nvmtl_sampler_float_bits(s->minLod),
        nvmtl_sampler_float_bits(s->maxLod), s->borderColor,
        s->unnormalizedCoordinates
    }};
    return 0;
}

static uint32_t nvmtl_sampler_key_bucket(const nvmtl_sampler_key *key)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < sizeof(key->words) / sizeof(key->words[0]); ++i)
        hash = (hash ^ key->words[i]) * 16777619u;
    hash ^= hash >> 16;
    return hash & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

static uint32_t nvmtl_sampler_handle_bucket(VkSampler handle)
{
    uint64_t bits = (uint64_t)(uintptr_t)handle;
    bits ^= bits >> 33;
    bits *= UINT64_C(0xff51afd7ed558ccd);
    bits ^= bits >> 33;
    return (uint32_t)bits & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

static VkResult nvmtl_sampler_acquire(const VkSamplerCreateInfo *info, VkSampler *out)
{
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    nvmtl_sampler_key key;
    if (nvmtl_sampler_make_key(info, &key)) return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t state_bucket = nvmtl_sampler_key_bucket(&key);
    pthread_mutex_lock(&g_sampler_intern_lock);
    for (uint32_t i = g_sampler_state_heads[state_bucket]; i; i = g_sampler_entries[i].state_next) {
        nvmtl_sampler_intern_entry *entry = &g_sampler_entries[i];
        if (memcmp(&entry->key, &key, sizeof(key)) != 0) continue;
        if (entry->refs == UINT64_MAX) {
            pthread_mutex_unlock(&g_sampler_intern_lock);
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        ++entry->refs;
        *out = entry->handle;
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_SUCCESS;
    }
    uint32_t capacity = g_lim.maxSamplerAllocationCount;
    if (capacity > NVMTL_SAMPLER_INTERN_CAP) capacity = NVMTL_SAMPLER_INTERN_CAP;
    if (g_sampler_intern_live >= capacity) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    VkSampler handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateSampler(g_dev, info, NULL, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    uint32_t index;
    if (g_sampler_intern_free) {
        index = g_sampler_intern_free;
        g_sampler_intern_free = g_sampler_entries[index].state_next;
    } else {
        index = g_sampler_intern_next++;
    }
    uint32_t handle_bucket = nvmtl_sampler_handle_bucket(handle);
    g_sampler_entries[index] = (nvmtl_sampler_intern_entry){
        .key = key, .handle = handle, .refs = 1,
        .state_next = g_sampler_state_heads[state_bucket],
        .handle_next = g_sampler_handle_heads[handle_bucket]
    };
    g_sampler_state_heads[state_bucket] = index;
    g_sampler_handle_heads[handle_bucket] = index;
    ++g_sampler_intern_live;
    *out = handle;
    pthread_mutex_unlock(&g_sampler_intern_lock);
    return VK_SUCCESS;
}

static void nvmtl_sampler_release(VkSampler handle)
{
    if (handle == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_sampler_intern_lock);
    uint32_t *handle_link = &g_sampler_handle_heads[nvmtl_sampler_handle_bucket(handle)];
    while (*handle_link && g_sampler_entries[*handle_link].handle != handle)
        handle_link = &g_sampler_entries[*handle_link].handle_next;
    if (!*handle_link) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        nvlog("sampler release: handle is not owned by the sampler interner");
        return;
    }
    uint32_t index = *handle_link;
    nvmtl_sampler_intern_entry *entry = &g_sampler_entries[index];
    if (--entry->refs == 0) {
        *handle_link = entry->handle_next;
        uint32_t *state_link = &g_sampler_state_heads[nvmtl_sampler_key_bucket(&entry->key)];
        while (*state_link != index)
            state_link = &g_sampler_entries[*state_link].state_next;
        *state_link = entry->state_next;

        pvkDestroySampler(g_dev, handle, NULL);
        *entry = (nvmtl_sampler_intern_entry){ .state_next = g_sampler_intern_free };
        g_sampler_intern_free = index;
        --g_sampler_intern_live;
    }
    pthread_mutex_unlock(&g_sampler_intern_lock);
}


static int nvmtl_table_ubo(void)
{
    static int v = -1;
    if (v < 0) {
        (void)nvmtl_xlate_ready();
        const char *e = getenv("NVMTL_TABLE_SSBO");
        v = g_scalar_layout && xlate_lower_ex && !(e && e[0] == '1');
        nvlog("G1: address table (binding 640) is %s (NVMTL_TABLE_SSBO=%s, scalarBlockLayout %d, translator lower_ex %s)",
              v ? "a UNIFORM_BUFFER_DYNAMIC - an NVK constant bank, read with ldc" : "a STORAGE buffer (as before)", e ? e : "unset",
              g_scalar_layout, xlate_lower_ex ? "yes" : "NO");
    }
    return v;
}
static VkDescriptorType binding_type(uint32_t i)
{
    if (i == NVMTL_ADDRESS_BINDING && nvmtl_table_ubo()) return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    if (i >= NVMTL_STEX_BASE) return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (i < NVMTL_NBUF || i == NVMTL_ADDRESS_BINDING) return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (i < NVMTL_NBUF + NVMTL_NTEX) return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    return VK_DESCRIPTOR_TYPE_SAMPLER;
}

static int nvmtl_desc_pool_open(void)
{
    if (g_ndescPools == NVMTL_MAX_POOLS) {
        nvlog("vk: descriptor pool CEILING: %u pools (up to %d sets each) all live in one frame — draws are being skipped", g_ndescPools, NVMTL_MAX_SETS);
        return -1;
    }
    // A pool is a wired, CPU-mapped buffer of ~9 KB a set: 4096 sets made every Metal process hold 36 MiB from its first
    // draw, Finder included (10-26, the Mac out of memory). The first pool takes 256 sets and each next one twice the
    // last, up to 4096; allocation tries every open pool before opening another.
    const uint32_t sets = g_ndescPools < 4 ? 256u << g_ndescPools : NVMTL_MAX_SETS;
    VkDescriptorPoolSize sizes[6] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NVMTL_NBUF * sets },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  NVMTL_NTEX  * sets },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        NVMTL_NSAMP * sets },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  NVMTL_NSTEX * sets },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets } };   /* address table at binding 640 */
    VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
        VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, sets, 6, sizes };
    static const VkDescriptorType mut4[4] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    static const VkDescriptorType bufTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR };
    VkMutableDescriptorTypeListEXT plists[6] = { { 0, NULL }, { 0, NULL }, { 4, mut4 }, { 0, NULL }, { 4, mut4 }, { 0, NULL } };
    VkMutableDescriptorTypeCreateInfoEXT pmi = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, 6, plists };
    if (g_mutable_layout) { sizes[2].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; pci.pNext = &pmi; }
    if (g_mutable_stex) sizes[4].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; else plists[4] = (VkMutableDescriptorTypeListEXT){ 0, NULL };
    if (g_mutable_buf) { sizes[1].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; plists[1] = (VkMutableDescriptorTypeListEXT){ 2, bufTypes }; }
    VKCK(pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_descPools[g_ndescPools]), "vkCreateDescriptorPool");
    g_ndescPools++;
    if (g_ndescPools > 1)
        nvlog("vk: descriptor pool %u opened (%u sets) — the open ones were full", g_ndescPools, sets);
    return 0;
}

static int g_descriptor_state;
static void nvmtl_vk_zero_dummies(void);
static int ensure_descriptors_locked(void)
{
    if (g_descriptor_state) return g_descriptor_state == 1 ? 0 : -1;
    g_descriptor_state = -1;
    // In ascending binding numbers: the address table (internal slot 192, binding 640) goes after the storage textures
    // (480-607). RADV sorts the bindings and then reads pMutableDescriptorTypeLists by the SORTED index, while the lists
    // follow pBindings: with the table in the middle every storage binding got its neighbour's list, binding 480 an
    // empty one (size 0), and the storage textures 0 and 1 shared one descriptor - a kernel wrote the next kernel's
    // output instead of its own, and CoreImage's blurs and 5x5/7x7 convolutions came out transparent (2026-10-21).
    VkDescriptorSetLayoutBinding b[NVMTL_NBIND];
    for (uint32_t k = 0, i; k < NVMTL_NBIND; k++) {
        i = k < NVMTL_ADDRESS_BINDING ? k : k + 1 < NVMTL_NBIND ? k + 1 : NVMTL_ADDRESS_BINDING;
        b[k].binding = NVMTL_BINDING_NUMBER(i); b[k].descriptorType = binding_type(i); b[k].descriptorCount = 1;
        b[k].stageFlags = VK_SHADER_STAGE_ALL; b[k].pImmutableSamplers = NULL;
    }
    for (uint32_t k = 1; k < NVMTL_NBIND; k++)
        if (b[k].binding <= b[k - 1].binding) { nvlog("vk: set layout bindings out of order at %u (%u after %u)", k, b[k].binding, b[k - 1].binding); break; }
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NBIND, b };
    static const VkDescriptorType texTypes[2] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER };
    static const VkDescriptorType stexTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    static const VkDescriptorType bufTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR };
    static VkMutableDescriptorTypeListEXT mlists[NVMTL_NBIND];
    VkMutableDescriptorTypeCreateInfoEXT mci = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, NVMTL_NBIND, mlists };
    g_mutable_layout = g_mutable;
    g_mutable_stex = g_mutable_layout && !getenv("NVMTL_MUT_NOSTEX");
    g_mutable_buf = g_mutable_layout && g_rt_desc;
    if (g_mutable_layout) {
        for (uint32_t i = 0; i < NVMTL_NBIND; i++) {
            mlists[i] = (VkMutableDescriptorTypeListEXT){ 0, NULL };
            if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, texTypes }; }
            else if (g_mutable_buf && b[i].binding < NVMTL_NBUF) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, bufTypes }; }
            else if (g_mutable_stex && b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, stexTypes }; }
        }
        lci.pNext = &mci;
    }
    VKCK(pvkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_setLayout), "vkCreateDescriptorSetLayout");
    if (nvmtl_desc_pool_open()) return -1;
    if (nvmtl_vk_buffer_create(256, 1, &g_dummyBuf)) return -1;
    if (nvmtl_vk_image_create_fmt(1, 1, 0, &g_dummyImg)) return -1;
    if (nvmtl_vk_image_create_ex2(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, &g_dummyStex) || !g_dummyStex.storage) {
        nvlog("vk: NO storage dummy image (RGBA8 storage refused) — a declared-but-unbound storage texture stays unwritten");
        g_dummyStex.view = NULL;
    } else {
        g_dummyStexViews[NVMTL_STEX_DIM_2D] = g_dummyStex.view;
        /* Dimension-matched dummy storage pool: 1D (1 layer), 2D/Cube (6 layers), and 3D (1x1x1).
         * Every declared-but-unbound storage image binding gets a matching VkImageViewType in GENERAL layout. */
        if (nvmtl_vk_image_create_typed(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, 0, 1, &g_dummyStexPool[NVMTL_DUMMY_BACKING_1D]) == 0
            && g_dummyStexPool[NVMTL_DUMMY_BACKING_1D].storage) {
            g_dummyStexViews[NVMTL_STEX_DIM_1D] = g_dummyStexPool[NVMTL_DUMMY_BACKING_1D].view;
            void *v1a = NULL;
            if (nvmtl_vk_image_view_create_range(&g_dummyStexPool[NVMTL_DUMMY_BACKING_1D], VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 1, 0, 1, 1, &v1a) == 0)
                g_dummyStexViews[NVMTL_STEX_DIM_1D_ARRAY] = v1a;
        }
        if (nvmtl_vk_image_create_typed(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, 5, 6, &g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE]) == 0
            && g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE].storage) {
            g_dummyStexViews[NVMTL_STEX_DIM_CUBE] = g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE].view;
            void *v2a = NULL, *vca = NULL;
            if (nvmtl_vk_image_view_create_range(&g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE], VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 1, 0, 1, 3, &v2a) == 0)
                g_dummyStexViews[NVMTL_STEX_DIM_2D_ARRAY] = v2a;
            if (nvmtl_vk_image_view_create_range(&g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE], VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 1, 0, 6, 6, &vca) == 0)
                g_dummyStexViews[NVMTL_STEX_DIM_CUBE_ARRAY] = vca;
        }
        if (nvmtl_vk_image_create_typed(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, 7, 1, &g_dummyStexPool[NVMTL_DUMMY_BACKING_3D]) == 0
            && g_dummyStexPool[NVMTL_DUMMY_BACKING_3D].storage) {
            g_dummyStexViews[NVMTL_STEX_DIM_3D] = g_dummyStexPool[NVMTL_DUMMY_BACKING_3D].view;
        }
    }
    if (g_mutable && nvmtl_vk_texel_view_create(&g_dummyBuf, 0, 256, VK_FORMAT_R8G8B8A8_UNORM, 1, &g_dummyTexAlias, &g_dummyTexView, NULL)) {
        nvlog("vk: par3 NO texel dummy — texture buffers are turned OFF for this process (the layout stays mutable)"); g_mutable = 0; }
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.maxLod = VK_LOD_CLAMP_NONE;
    VKCK(nvmtl_sampler_acquire(&sci, &g_dummySampler), "sampler acquire (dummy)");
    nvmtl_vk_zero_dummies();
    if (g_bindless) {
        VkDescriptorBindingFlags hf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                      VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
        // binding 0: sampled images; binding 1: samplers, the translator's BINDLESS_SAMPLER_BINDING (a sampler an argument
        // buffer holds is read as the slot in the low word of its gpuResourceID, nvmtl_vk_bindless_sampler_slot)
        // NVMTL_NO_ARGBUF_SAMPLERS=1 leaves the sampler binding out. A device that refuses the two-binding heap gets the
        // one-binding heap (below), never none: a heap that fails to create turns every bindless texture off.
        const char *nas = getenv("NVMTL_NO_ARGBUF_SAMPLERS"); uint32_t hnb = (nas && nas[0] == '1') ? 1u : 2u;
        const VkDescriptorBindingFlags hfs[2] = { hf, hf };
        VkDescriptorSetLayoutBindingFlagsCreateInfo hfi = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, hnb, hfs };
        VkDescriptorSetLayoutBinding hb[2] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL },
                                               { 1, VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_BINDLESS_SAMPLER_SLOTS, VK_SHADER_STAGE_ALL, NULL } };
        VkDescriptorSetLayoutCreateInfo hli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &hfi,
                                                VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, hnb, hb };
        VkDescriptorPoolSize hs[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS }, { VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_BINDLESS_SAMPLER_SLOTS } };
        VkDescriptorPoolCreateInfo hpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
                                           VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 1, hnb, hs };
        VkDescriptorSetLayout hl = VK_NULL_HANDLE; VkDescriptorPool hp = VK_NULL_HANDLE; VkDescriptorSet hset = VK_NULL_HANDLE;
        VkResult hr = VK_ERROR_UNKNOWN;
        for (;;) {
            hfi.bindingCount = hli.bindingCount = hpi.poolSizeCount = hnb;
            hr = pvkCreateDescriptorSetLayout(g_dev, &hli, NULL, &hl);
            if (hr == VK_SUCCESS) hr = pvkCreateDescriptorPool(g_dev, &hpi, NULL, &hp);
            if (hr == VK_SUCCESS) { VkDescriptorSetAllocateInfo hai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, hp, 1, &hl };
                                    hr = pvkAllocateDescriptorSets(g_dev, &hai, &hset); }
            if (hr == VK_SUCCESS || hnb == 1) break;
            nvlog("vk: BINDLESS heap with the sampler binding refused (vk result %d) - the texture-only heap instead; argument-buffer samplers read the default", (int)hr);
            if (hp) { pvkDestroyDescriptorPool(g_dev, hp, NULL); hp = VK_NULL_HANDLE; }
            if (hl) { pvkDestroyDescriptorSetLayout(g_dev, hl, NULL); hl = VK_NULL_HANDLE; }
            hset = VK_NULL_HANDLE; hnb = 1;
        }
        VkDescriptorImageInfo *fill = hr == VK_SUCCESS ? (VkDescriptorImageInfo *)malloc(sizeof *fill * NVMTL_BINDLESS_SLOTS) : NULL;
        if (fill && g_dummyImg.view) {
            for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++)
                fill[k] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet hw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 0, 0, NVMTL_BINDLESS_SLOTS,
                                        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, fill, NULL, NULL };
            pvkUpdateDescriptorSets(g_dev, 1, &hw, 0, NULL);
            static VkDescriptorImageInfo sfill[NVMTL_BINDLESS_SAMPLER_SLOTS];
            for (uint32_t k = 0; k < NVMTL_BINDLESS_SAMPLER_SLOTS; k++)
                sfill[k] = (VkDescriptorImageInfo){ (VkSampler)g_dummySampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
            VkWriteDescriptorSet sw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 1, 0, NVMTL_BINDLESS_SAMPLER_SLOTS,
                                        VK_DESCRIPTOR_TYPE_SAMPLER, sfill, NULL, NULL };
            if (hnb == 2) { pvkUpdateDescriptorSets(g_dev, 1, &sw, 0, NULL); g_heap_sampler_binding = 1; }
            g_heapLayout = hl; g_heapPool = hp; g_heapSet = hset;
            nvlog("vk: BINDLESS heap ready - set 2, %d sampled images, every slot the dummy until a texture asks for its gpuResourceID", NVMTL_BINDLESS_SLOTS);
        } else {
            nvlog("vk: BINDLESS heap NOT created (vk result %d, fill %s) - gpuResourceID stays a lookup token, a runtime-indexed texture reads element 0",
                  (int)hr, fill ? "ok" : "none");
        }
        free(fill);
    }

    nvlog("vk: descriptor model ready — set 0, %d bindings (buffers 0-%d, textures %d-%d, samplers %d-%d)",
          NVMTL_NBIND, NVMTL_NBUF - 1, NVMTL_NBUF, NVMTL_NBUF + NVMTL_NTEX - 1, NVMTL_NBUF + NVMTL_NTEX, NVMTL_ADDRESS_BINDING - 1);
    nvlog("vk: + address table at %d, storage textures %d-%d (dummy %s)", NVMTL_ADDRESS_BINDING_NUMBER,
          NVMTL_STEX_BINDING_NUMBER, NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX - 1, g_dummyStex.view ? "ok" : "MISSING");
    g_descriptor_state = 1;
    return 0;
}

static int ensure_descriptors(void) {
    pthread_mutex_lock(&g_desc_lock);
    int result = ensure_descriptors_locked();
    pthread_mutex_unlock(&g_desc_lock);
    return result;
}

static void nvmtl_heap_write_locked(uint32_t slot, void *view)
{
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, (VkImageView)view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 0, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, NULL, NULL };
    pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
}
// A heap slot for a sampler an argument buffer carries (Metal argument buffers hold samplers by gpuResourceID). Samplers
// come from nvmtl_sampler_acquire's cache, so one VkSampler per distinct state: slots are kept for the process and shared
// by every sampler object with that state. 0 = no slot (no heap, or 2047 distinct states already placed).
static void *g_heap_samplers[NVMTL_BINDLESS_SAMPLER_SLOTS]; static uint32_t g_heap_sampler_n = 1;
uint32_t nvmtl_vk_bindless_sampler_slot(void *vksampler)
{
    if (!vksampler || ensure_descriptors() || !g_heapSet || !g_heap_sampler_binding) return 0;
    uint32_t slot = 0;
    pthread_mutex_lock(&g_heap_lock);
    for (uint32_t k = 1; k < g_heap_sampler_n; k++) if (g_heap_samplers[k] == vksampler) { slot = k; break; }
    if (!slot && g_heap_sampler_n < NVMTL_BINDLESS_SAMPLER_SLOTS) {
        slot = g_heap_sampler_n++; g_heap_samplers[slot] = vksampler;
        VkDescriptorImageInfo ii = { (VkSampler)vksampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 1, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii, NULL, NULL };
        pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
    }
    pthread_mutex_unlock(&g_heap_lock);
    if (!slot) { static int said; if (!said++) nvlog("vk: BINDLESS sampler heap FULL (%d states) - an argument-buffer sampler reads the default", NVMTL_BINDLESS_SAMPLER_SLOTS - 1); }
    return slot;
}
uint32_t nvmtl_vk_bindless_put(void *view)
{
    if (!view || ensure_descriptors() || !g_heapSet) return 0;
    uint32_t slot = 0, live = 0;
    pthread_mutex_lock(&g_heap_lock);
    if (g_heap_next < NVMTL_BINDLESS_SLOTS) slot = g_heap_next++;
    else if (g_heap_fifo_n > NVMTL_BINDLESS_QUARANTINE) {
        slot = g_heap_fifo[g_heap_fifo_head]; g_heap_fifo_head = (g_heap_fifo_head + 1) % NVMTL_BINDLESS_SLOTS; g_heap_fifo_n--;
    }
    if (slot) { nvmtl_heap_write_locked(slot, view); live = ++g_heap_live; }
    pthread_mutex_unlock(&g_heap_lock);
    if (!slot) { static int said; if (!said++) nvlog("vk: BINDLESS heap FULL (%d live) - this texture gets a lookup token, not a slot", NVMTL_BINDLESS_SLOTS); }
    else if ((live & 0xFFF) == 0) nvlog("vk: BINDLESS heap census - %u textures hold slots", live);
    return slot;
}
void nvmtl_vk_bindless_drop(uint32_t slot);
#define NVMTL_BL_CAP (1u << 18)
static void **g_bl_key; static uint32_t *g_bl_val; static uint32_t g_bl_n; static pthread_mutex_t g_bl_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t nvmtl_bl_hash(const void *p) { uint64_t x = (uint64_t)(uintptr_t)p; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (uint32_t)x & (NVMTL_BL_CAP - 1); }
static int nvmtl_bl_find_locked(const void *v) { uint32_t h = nvmtl_bl_hash(v); while (g_bl_key[h]) { if (g_bl_key[h] == v) return (int)h; h = (h + 1) & (NVMTL_BL_CAP - 1); } return -1; }
uint32_t nvmtl_bl_slot(void *view)
{
    if (!view || !g_heapSet) return 0;
    pthread_mutex_lock(&g_bl_lock);
    if (!g_bl_key) { g_bl_key = (void **)calloc(NVMTL_BL_CAP, sizeof *g_bl_key); g_bl_val = (uint32_t *)calloc(NVMTL_BL_CAP, sizeof *g_bl_val);
        if (!g_bl_key || !g_bl_val) { free(g_bl_key); free(g_bl_val); g_bl_key = NULL; g_bl_val = NULL; pthread_mutex_unlock(&g_bl_lock); return 0; } }
    int at = nvmtl_bl_find_locked(view);
    if (at >= 0) { uint32_t s = g_bl_val[at]; pthread_mutex_unlock(&g_bl_lock); return s; }
    const int full = g_bl_n >= NVMTL_BL_CAP / 2;
    pthread_mutex_unlock(&g_bl_lock);
    if (full) { static int said; if (!said++) nvlog("vk: bindless-all map FULL - this texture reads the dummy"); return 0; }
    uint32_t s = nvmtl_vk_bindless_put(view);
    if (!s) return 0;
    pthread_mutex_lock(&g_bl_lock);
    at = nvmtl_bl_find_locked(view);
    if (at >= 0) { uint32_t won = g_bl_val[at]; pthread_mutex_unlock(&g_bl_lock); nvmtl_vk_bindless_drop(s); return won; }
    uint32_t h = nvmtl_bl_hash(view); while (g_bl_key[h]) h = (h + 1) & (NVMTL_BL_CAP - 1);
    g_bl_key[h] = view; g_bl_val[h] = s; g_bl_n++;
    pthread_mutex_unlock(&g_bl_lock);
    { static unsigned said; if (said++ < 2) nvlog("vk: bindless-all - textures reach shaders as heap slots in the per-draw table (first slot %u)", s); }
    return s;
}
static void nvmtl_bl_forget(const void *view)
{
    if (!view) return;
    pthread_mutex_lock(&g_bl_lock);
    int at = g_bl_key ? nvmtl_bl_find_locked(view) : -1;
    if (at < 0) { pthread_mutex_unlock(&g_bl_lock); return; }
    uint32_t slot = g_bl_val[at], i = (uint32_t)at, j = i;
    g_bl_key[i] = NULL; g_bl_n--;
    for (;;) {
        j = (j + 1) & (NVMTL_BL_CAP - 1);
        if (!g_bl_key[j]) break;
        uint32_t k = nvmtl_bl_hash(g_bl_key[j]);
        if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) { g_bl_key[i] = g_bl_key[j]; g_bl_val[i] = g_bl_val[j]; g_bl_key[j] = NULL; i = j; }
    }
    pthread_mutex_unlock(&g_bl_lock);
    nvmtl_vk_bindless_drop(slot);
}
static PFN_vkDestroyImageView g_bl_real_destroy_view;
static VKAPI_ATTR void VKAPI_CALL nvmtl_bl_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{ nvmtl_bl_forget((const void *)v); g_bl_real_destroy_view(d, v, a); }
void nvmtl_bl_hook_destroy(void) { if (!g_bl_real_destroy_view && pvkDestroyImageView) { g_bl_real_destroy_view = pvkDestroyImageView; pvkDestroyImageView = nvmtl_bl_destroy_view; } }
void nvmtl_vk_bindless_drop(uint32_t slot)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS) return;
    pthread_mutex_lock(&g_heap_lock);
    nvmtl_heap_write_locked(slot, g_dummyImg.view);
    g_heap_fifo[(g_heap_fifo_head + g_heap_fifo_n) % NVMTL_BINDLESS_SLOTS] = slot; g_heap_fifo_n++;
    if (g_heap_live) g_heap_live--;
    pthread_mutex_unlock(&g_heap_lock);
}

int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset);

static int nvmtl_bind_slot(nvk_cmdbuf *c, uint32_t set, uint32_t binding, uint8_t kind, void *h, size_t off)
{
    if (!c) return -1;
    /* binding < NVMTL_NBIND (321) and NVMTL_BIND_WORDS == ceil(321/64) == 6,
     * so (binding >> 6) <= 5: the chg word index is always in bounds. The
     * slot update (mutual exclusion between buffers and acceleration
     * structures, dirty/chg masks) lives in nvmtl_rt_desc.h so the offline
     * test exercises the production logic. */
    if (!c->table) {
        c->table = calloc(1, sizeof(nvmtl_bindtable));
        if (!c->table) { nvlog("vk: out of memory for the binding table"); return -1; }
    }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    return nvmtl_rt_slot_bind(t->s, t->dirty, t->chg, t->texgen, set, binding, kind, h, off);
}

int nvmtl_vk_emb_same(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1 || !fn || n > NVMTL_EMB_KEYMAX || !nvmtl_dirty_only_on()) return 0;
    return t->emb_fn[set] == fn && t->emb_gen[set] == t->texgen[set] && t->emb_n[set] == n && !memcmp(t->emb_key[set], key, (size_t)n * 8);
}
void nvmtl_vk_emb_note(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1) return;
    if (!fn || n > NVMTL_EMB_KEYMAX) { t->emb_fn[set] = NULL; return; }
    t->emb_fn[set] = fn; t->emb_gen[set] = t->texgen[set]; t->emb_n[set] = n; memcpy(t->emb_key[set], key, (size_t)n * 8);
}
int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (set > 1 || index >= NVMTL_NBUF || !c->table) return -1;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (t->s[set][index].kind != NVMTL_SLOT_BUF) return -1;
    if (offset >= t->s[set][index].size) { nvlog("buffer offset %zu exceeds buffer length %zu", offset, t->s[set][index].size); return -1; }
    if (t->s[set][index].off != offset) { t->dirty[set] = 1; t->chg[set][index >> 6] |= 1ull << (index & 63); }
    t->s[set][index].off = offset;
    return 0;
}

#define NVMTL_TABLES_PER_PAGE 256
#define NVMTL_TABLE_BYTES ((2 * NVMTL_NBUF + NVMTL_NTEX) * sizeof(uint64_t))
typedef struct nvmtl_address_page { nvk_buffer buffer; struct nvmtl_address_page *next; } nvmtl_address_page;
#define NVMTL_KEEP 256
static pthread_mutex_t g_keep_lock = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool g_keep_pool[NVMTL_KEEP]; static unsigned g_keep_npool;
static nvmtl_address_page *g_keep_page[NVMTL_KEEP]; static unsigned g_keep_npage;
static int nvmtl_keep_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_POOL_REUSE");
        on = (!e || e[0] == '1') && getenv("NVMTL_NO_POOL_REUSE") == NULL;
        if (on) nvlog("vk: pool reuse ON (witness-guarded default) - empty command pools and address pages kept (<= %d), reused only on THE WITNESS", NVMTL_KEEP);
        else nvlog("vk: pool reuse OFF by environment - command pools and address pages are created and destroyed per commit");
    }
    return on;
}
static VkCommandPool nvmtl_keep_pool_pop(void)
{
    VkCommandPool p = VK_NULL_HANDLE;
    if (!nvmtl_keep_on()) return p;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npool) p = g_keep_pool[--g_keep_npool]; pthread_mutex_unlock(&g_keep_lock);
    return p;
}
static int nvmtl_keep_pool_push(VkCommandPool p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npool < NVMTL_KEEP) { g_keep_pool[g_keep_npool++] = p; kept = 1; } pthread_mutex_unlock(&g_keep_lock);
    return kept;
}
static nvmtl_address_page *nvmtl_keep_page_pop(void)
{
    nvmtl_address_page *p = NULL;
    if (!nvmtl_keep_on()) return p;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage) p = g_keep_page[--g_keep_npage]; pthread_mutex_unlock(&g_keep_lock);
    return p;
}
static int nvmtl_keep_page_push(nvmtl_address_page *p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage < NVMTL_KEEP) { p->next = NULL; g_keep_page[g_keep_npage++] = p; kept = 1; } pthread_mutex_unlock(&g_keep_lock);
    return kept;
}
#define NVMTL_WIT_SLOTS 4096u
#define NVMTL_WSEQ_BLIND 0xFFFFFFFFu
static nvk_buffer g_wit; static int g_wit_state;
static uint32_t g_wit_seq;
static uint64_t g_wit_ok, g_wit_waited, g_wit_leak, g_wit_blind, g_wit_ctl_run, g_wit_ctl_fired;
static int nvmtl_wit_ready(void)
{
    int st = __atomic_load_n(&g_wit_state, __ATOMIC_ACQUIRE);
    if (st) return st > 0;
    pthread_mutex_lock(&g_keep_lock);
    st = g_wit_state;
    if (!st) {
        if (nvmtl_vk_buffer_create(NVMTL_WIT_SLOTS * 4, 1, &g_wit) == 0 && g_wit.map) { memset(g_wit.map, 0, NVMTL_WIT_SLOTS * 4); st = 1; }
        else { nvmtl_vk_buffer_destroy(&g_wit); st = -1;
               nvlog("vk: keep witness buffer REFUSED - command pools and address pages go back to create/destroy per commit"); }
        __atomic_store_n(&g_wit_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_keep_lock);
    return st > 0;
}
static uint32_t nvmtl_wit_read(uint32_t s) { return ((volatile uint32_t *)g_wit.map)[s % NVMTL_WIT_SLOTS]; }
static uint32_t nvmtl_wit_record(nvk_cmdbuf *c)
{
    /* A command buffer that ran compiled machine code is never certified for reuse: the program, its
     * constant bank and its launch descriptor come from this pool's upload memory outside what the
     * witness proves finished, so a kept pool could be overwritten while the GPU still reads them. */
    if (c->in_rp || c->direct_sass || !nvmtl_wit_ready()) { __atomic_add_fetch(&g_wit_blind, 1, __ATOMIC_RELAXED); return NVMTL_WSEQ_BLIND; }
    uint32_t s;
    do s = __atomic_add_fetch(&g_wit_seq, 1, __ATOMIC_RELAXED); while (s == 0 || s == NVMTL_WSEQ_BLIND);
    VkMemoryBarrier toT = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toT, 0, NULL, 0, NULL);
    pvkCmdFillBuffer(c->cb, (VkBuffer)g_wit.buf, (VkDeviceSize)(s % NVMTL_WIT_SLOTS) * 4, 4, s);
    VkMemoryBarrier toH = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toH, 0, NULL, 0, NULL);
    return s;
}
static void nvmtl_wit_control(uint32_t s)
{
    static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_KEEP_WITNESS_CONTROL"); on = e && e[0] == '1'; }
    if (!on || s == 0 || s == NVMTL_WSEQ_BLIND) return;
    __atomic_add_fetch(&g_wit_ctl_run, 1, __ATOMIC_RELAXED);
    if (nvmtl_wit_read(s) != s) __atomic_add_fetch(&g_wit_ctl_fired, 1, __ATOMIC_RELAXED);
    else nvlog("vk: keep witness CONTROL DID NOT FIRE - slot already held %u before its submit; the witness proves nothing", s);
}
static int nvmtl_keep_verdict(uint32_t s)
{
    if (!nvmtl_keep_on() || s == NVMTL_WSEQ_BLIND) return 0;
    if (s == 0) return 1;
    if (g_state != 1 || g_wit_state <= 0) return -1;
    if (nvmtl_wit_read(s) == s) { __atomic_add_fetch(&g_wit_ok, 1, __ATOMIC_RELAXED); return 1; }
    static long wait_ms = -1; if (wait_ms < 0) { const char *e = getenv("NVMTL_WIT_WAIT_MS"); wait_ms = e ? atol(e) : 1000; }
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (;;) {
        const uint32_t v = nvmtl_wit_read(s);
        const uint64_t us = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000;
        if (v == s) {
            if (!__atomic_fetch_add(&g_wit_waited, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u landed only %llu us AFTER the flush returned - the flush is not synchronous any more", s, (unsigned long long)us);
            return 1;
        }
        if (us >= (uint64_t)wait_ms * 1000) {
            if (!__atomic_fetch_add(&g_wit_leak, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u NOT seen after %ld ms (slot holds %u) - pool and pages LEAKED, not reused", s, wait_ms, v);
            return -1;
        }
        if (us < 1000) sched_yield(); else usleep(50);
    }
}
static int g_perf_on = -1;
static pthread_mutex_t g_perf_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t n, ns, bytes; } nvmtl_perf_acc;
static nvmtl_perf_acc g_perf[NVP_N]; static uint64_t g_perf_last;
static __thread int g_perf_kind;
uint64_t nvmtl_perf_now(void)
{
    if (g_perf_on < 0) { const char *e = getenv("NVMTL_PERF_LOG"); g_perf_on = e && e[0] && e[0] != '0'; }
    return g_perf_on ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
}
void nvmtl_perf_note(int what, uint64_t t0, uint64_t bytes)
{
    if (!t0 || what < 0 || what >= NVP_N) return;
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    pthread_mutex_lock(&g_perf_lock); g_perf[what].n++; g_perf[what].ns += dt; g_perf[what].bytes += bytes; pthread_mutex_unlock(&g_perf_lock);
}
static void nvmtl_perf_submit(unsigned sets, const uint64_t *pt)
{
    if (!pt[0]) return;
    static const char *const nm[NVP_N] = { "begin", "bufnew", "bufpool", "bufdel", "heap", "syncin", "syncout", "copy" };
    char s[640]; int k = 0; s[0] = 0;
    pthread_mutex_lock(&g_perf_lock);
    const double gap = !g_perf_kind && g_perf_last ? (double)(pt[0] - g_perf_last) / 1e3 : 0;
    for (int i = 0; i < NVP_N; i++) if (g_perf[i].n && k < (int)sizeof s - 64)
        k += snprintf(s + k, sizeof s - (size_t)k, " %s %llu:%.1f:%lluK", nm[i], (unsigned long long)g_perf[i].n,
                      (double)g_perf[i].ns / 1e3, (unsigned long long)(g_perf[i].bytes >> 10));
    memset(g_perf, 0, sizeof g_perf);
    if (!g_perf_kind) g_perf_last = pt[7];
    pthread_mutex_unlock(&g_perf_lock);
    fprintf(stderr, "PERFSUB k%d sets %u gap %.1f hook %.1f end %.1f fence %.1f submit %.1f wait %.1f retire %.1f wit %llu:%llu:%llu:%llu ctl %llu/%llu |%s\n",
            g_perf_kind, sets, gap, (double)(pt[1] - pt[0]) / 1e3, (double)(pt[2] - pt[1]) / 1e3, (double)(pt[3] - pt[2]) / 1e3,
            (double)(pt[4] - pt[3]) / 1e3, (double)(pt[5] - pt[4]) / 1e3, (double)(pt[7] - pt[6]) / 1e3,
            (unsigned long long)g_wit_ok, (unsigned long long)g_wit_waited, (unsigned long long)g_wit_leak,
            (unsigned long long)g_wit_blind, (unsigned long long)g_wit_ctl_fired, (unsigned long long)g_wit_ctl_run, s);
}
static int nvmtl_address_snapshot(nvk_cmdbuf *c, uint32_t which, VkDescriptorBufferInfo *out) {
    unsigned slot = c->address_count % NVMTL_TABLES_PER_PAGE;
    nvmtl_address_page *page = c->address_pages;
    if (slot == 0) {
        page = nvmtl_keep_page_pop();
        if (!page) {
            page = calloc(1, sizeof(*page));
            if (!page) return -1;
            if (nvmtl_vk_buffer_create(NVMTL_TABLE_BYTES * NVMTL_TABLES_PER_PAGE, 1, &page->buffer)) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); return -1; }
        }
        page->next = c->address_pages; c->address_pages = page;
    }
    uint64_t *addresses = (uint64_t *)((uint8_t *)page->buffer.map + slot * NVMTL_TABLE_BYTES);
    nvmtl_bindtable *t = c->table;
    for (unsigned i = 0; i < NVMTL_NBUF; ++i) {
        nvmtl_slot *s = t ? &t->s[which][i] : NULL;
        addresses[i] = s && s->kind == NVMTL_SLOT_BUF ? s->address + s->off : nvmtl_vk_buffer_address(&g_dummyBuf);
    }
    uint64_t self = nvmtl_vk_buffer_address(&page->buffer);
    if (!self) nvlog("address table: page has no device address - array_ref<void> arguments will read 0");
    else self += slot * NVMTL_TABLE_BYTES;
    for (unsigned i = 0; i < NVMTL_NBUF; ++i) addresses[NVMTL_NBUF + i] = self ? self + i * sizeof(uint64_t) : 0;
    for (unsigned i = 0; i < NVMTL_NTEX; ++i) {
        const nvmtl_slot *s = t ? &t->s[which][NVMTL_NBUF + i] : NULL;
        addresses[2 * NVMTL_NBUF + i] = (s && s->kind == NVMTL_SLOT_TEX && s->h) ? (uint64_t)s->size : 0;
    }
    *out = (VkDescriptorBufferInfo){ page->buffer.buf, slot * NVMTL_TABLE_BYTES, NVMTL_TABLE_BYTES };
    c->address_count++;
    return 0;
}

static void nvmtl_spirv_retarget_set(uint32_t *w, size_t words, uint32_t newSet)
{
    if (words < 5 || w[0] != 0x07230203u) return;
    size_t i = 5;
    while (i < words) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return;
        if (op == 71  && count >= 4 && w[i + 2] == 34  && w[i + 3] == 0) w[i + 3] = newSet;
        i += count;
    }
}

static uint32_t nvmtl_spirv_has_specid(const void *code, size_t words, uint32_t id)
{
    const uint32_t *w = code;
    for (size_t i = 5; i < words; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > words) return 0;
        if (op == 71 && wc >= 4 && w[i + 2] == 1 && w[i + 3] == id) return 1;
        if (op == 54) return 0;
        i += wc;
    }
    return 0;
}
static int nvmtl_spirv_uses_set(const void *code, size_t words, uint32_t set)
{
    const uint32_t *w = (const uint32_t *)code;
    if (!w || words < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < words; ) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return 0;
        if (op == 71 && count >= 4 && w[i + 2] == 34 && w[i + 3] == set) return 1;
        i += count;
    }
    return 0;
}

#define NVMTL_DESC_BATCH_MAX 32
static unsigned nvmtl_desc_batch(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("NVMTL_DESC_BATCH");
        n = e && *e ? atoi(e) : NVMTL_DESC_BATCH_MAX;
        if (n < 1) n = 1;
        if (n > NVMTL_DESC_BATCH_MAX) n = NVMTL_DESC_BATCH_MAX;
    }
    return (unsigned)n;
}
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb);
static VkDescriptorSet nvmtl_snapshot_set(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, NULL);
}
static VkDescriptorSet nvmtl_snapshot_set_t(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *tb)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, tb);
}
#define NVMTL_E78_HAS(m, i) (!(m) || (((m)[(i) >> 6] >> ((i) & 63)) & 1))
static VkDescriptorSet nvmtl_snapshot_set_md_dims(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                                  const uint8_t *stex_dims, VkDescriptorSet from, const uint64_t *copym);
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb)
{ return nvmtl_snapshot_set_md_dims(c, which, stex_hi, mask, tb, NULL, VK_NULL_HANDLE, NULL); }
#define NVMTL_COPY_HAS(m, i) ((m) && (((m)[(i) >> 6] >> ((i) & 63)) & 1))
static VkDescriptorSet nvmtl_snapshot_set_md_dims(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                                  const uint8_t *stex_dims, VkDescriptorSet from, const uint64_t *copym)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    if (c->ndcache) {
        set = (VkDescriptorSet)c->dcache[--c->ndcache];
        pool = (VkDescriptorPool)c->dcachepool;
        r = VK_SUCCESS;
        if (c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else { c->dcache[c->ndcache++] = (void *)set; c->skipped++; return VK_NULL_HANDLE; }
        }
    } else {
        pthread_mutex_lock(&g_desc_lock);
        if (ensure_descriptors_locked()) { pthread_mutex_unlock(&g_desc_lock); c->skipped++; return VK_NULL_HANDLE; }
        unsigned n = nvmtl_desc_batch();
        VkDescriptorSetLayout ls[NVMTL_DESC_BATCH_MAX];
        VkDescriptorSet got[NVMTL_DESC_BATCH_MAX];
        for (unsigned k = 0; k < NVMTL_DESC_BATCH_MAX; k++) ls[k] = g_setLayout;
        for (;;) {
            r = VK_ERROR_OUT_OF_POOL_MEMORY;
            for (unsigned k = g_ndescPools; k-- > 0 && r != VK_SUCCESS;) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[k], n, ls };
                pool = g_descPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
            }
            if (r != VK_SUCCESS && nvmtl_desc_pool_open() == 0) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[g_ndescPools - 1], n, ls };
                pool = g_descPools[g_ndescPools - 1]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
            }
            if (r == VK_SUCCESS || n == 1) break;
            n = 1;
        }
        if (r == VK_SUCCESS) {
            set = got[0];
            c->dcachepool = (void *)pool;
            for (unsigned k = 1; k < n; k++) c->dcache[c->ndcache++] = (void *)got[k];
        }
        if (r == VK_SUCCESS && c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else {
                pvkFreeDescriptorSets(g_dev, pool, 1, &set);
                if (c->ndcache) {
                    VkDescriptorSet back[NVMTL_DESC_BATCH_MAX];
                    for (unsigned k = 0; k < c->ndcache; k++) back[k] = (VkDescriptorSet)c->dcache[k];
                    pvkFreeDescriptorSets(g_dev, pool, c->ndcache, back);
                    c->ndcache = 0; c->dcachepool = NULL;
                }
                r = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        pthread_mutex_unlock(&g_desc_lock);
    }
    if (r != VK_SUCCESS) {
        nvlog("vk: descriptor set allocation FAILED (%d) with %u pools — this draw is SKIPPED, not recorded blind", r, g_ndescPools);
        c->skipped++; return VK_NULL_HANDLE;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set };
    VkWriteDescriptorSet w[NVMTL_NBIND];
    VkCopyDescriptorSet cp[NVMTL_NBIND]; uint32_t ncp = 0;
    if (!from) copym = NULL;
    VkDescriptorBufferInfo bi[NVMTL_NBIND];
    VkDescriptorImageInfo  ii[NVMTL_NBIND];
    VkBufferView tv[NVMTL_NBIND];
    VkAccelerationStructureKHR ash[NVMTL_NBUF];
    VkWriteDescriptorSetAccelerationStructureKHR asinfo[NVMTL_NBUF];
    VkDescriptorBufferInfo addressInfo;
    if (!g_mutable) tb = NULL;
    uint32_t dyn = 0; void *tab = NULL;
    if (NVMTL_E78_HAS(mask, NVMTL_ADDRESS_BINDING)) {
        if (nvmtl_address_snapshot(c, which, &addressInfo)) { c->skipped++; return VK_NULL_HANDLE; }
        // A dynamic-offset table is described from its page start and located per bind, so a set whose other
        // descriptors still hold can be bound again with a newer table on the same page (nvmtl_snapshot_set_c).
        if (nvmtl_table_ubo()) { dyn = (uint32_t)addressInfo.offset; tab = (void *)addressInfo.buffer; addressInfo.offset = 0; }
    }
    if (which < 2) { c->dyn_out[which] = dyn; c->tab_out[which] = tab; }
    VkDescriptorBufferInfo dummyB = { (VkBuffer)g_dummyBuf.buf, 0, VK_WHOLE_SIZE };
    VkDescriptorImageInfo  dummyI = { VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo  dummyS = { g_dummySampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    uint32_t nw = 0;
    for (uint32_t i = 0; i < NVMTL_STEX_BASE; i++) {
        if (!NVMTL_E78_HAS(mask, i)) continue;
        VkDescriptorType ty = binding_type(i);
        const nvmtl_slot *sl = t ? &t->s[which][i] : NULL;
        const VkDescriptorBufferInfo *pb = NULL; const VkDescriptorImageInfo *pi = NULL;
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            if (i == NVMTL_ADDRESS_BINDING) pb = &addressInfo;
            else if (sl && sl->kind == NVMTL_SLOT_BUF && (sl->off % NVMTL_SSBO_ALIGN) == 0) {
                bi[i] = (VkDescriptorBufferInfo){ (VkBuffer)sl->h, sl->off, VK_WHOLE_SIZE }; pb = &bi[i];
            } else {
                if (sl && sl->kind == NVMTL_SLOT_BUF) { static int said; if (!said++) nvlog("vk: buffer slot %u is bound at offset %zu, not a multiple of %d — reachable only through the address table", i, sl->off, NVMTL_SSBO_ALIGN); }
                pb = &dummyB;
            }
            if (i < NVMTL_NBUF && ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && g_mutable_buf) {
                const VkAccelerationStructureKHR *ah = NULL;
                if (sl && sl->kind == NVMTL_SLOT_AS && sl->h) {
                    ash[i] = (VkAccelerationStructureKHR)sl->h;
                    ah = &ash[i];
                }
                nvmtl_rt_build_buffer_write(&w[nw], &asinfo[i], set, NVMTL_BINDING_NUMBER(i),
                                            sl ? sl->kind : NVMTL_SLOT_NONE, ah, pb, 1);
                nw++;
                continue;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
            const uint32_t k = i - NVMTL_NBUF; const int wantT = tb && ((tb[k >> 6] >> (k & 63)) & 1);
            if (wantT) {
                tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView);
                w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &tv[i] };
                continue;
            }
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
            // A texture slot whose sampled view could not be built is recorded with a null handle. The descriptor
            // written for it is the dummy image, never the null handle: a null view reads as zero in NVK, and a
            // debug NVK asserts on any handle that is not a live image view.
            if (sl && sl->kind == NVMTL_SLOT_TEX && sl->h) { ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)sl->h, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }; pi = &ii[i]; }
            else {
                if (sl && sl->kind == NVMTL_SLOT_TEX) { static int said; if (!said++) nvlog("vk: texture slot %u is bound to a texture with no sampled view - the dummy image is bound instead (said once)", i - NVMTL_NBUF); }
                pi = &dummyI;
            }
        } else {
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
            // Same for a sampler slot: a sampler state whose VkSampler was never created binds the dummy sampler.
            if (sl && sl->kind == NVMTL_SLOT_SAMP && sl->h) { ii[i] = (VkDescriptorImageInfo){ (VkSampler)sl->h, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED }; pi = &ii[i]; }
            else {
                if (sl && sl->kind == NVMTL_SLOT_SAMP) { static int said; if (!said++) nvlog("vk: sampler slot %u is bound to a sampler state with no VkSampler - the dummy sampler is bound instead (said once)", i - NVMTL_NBUF - NVMTL_NTEX); }
                pi = &dummyS;
            }
        }
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, ty, pi, pb, NULL };
    }
    if (stex_hi > NVMTL_NSTEX) stex_hi = NVMTL_NSTEX;
    for (uint32_t j = 0; j < stex_hi; j++) {
        uint32_t i = NVMTL_STEX_BASE + j;
        const nvmtl_slot *sl = t ? &t->s[which][i] : NULL;
        if (tb && g_mutable_stex && ((tb[2 + (j >> 6)] >> (j & 63)) & 1)) {
            tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView);
            w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, &tv[i] };
            continue;
        }
        if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
        int bound = sl && sl->kind == NVMTL_SLOT_TEX && sl->h;
        uint8_t sdim = stex_dims ? stex_dims[j] : (uint8_t)NVMTL_STEX_DIM_2D;
        void *view = bound ? sl->h : nvmtl_dummy_stex_view_for_dim(sdim, g_dummyStexViews, g_dummyStex.view);
        if (!bound) { static int said; if (!said++) nvlog("vk: storage texture %u is declared by the shader (through %u, dim %u) but nothing writable is bound there — %s", j, stex_hi - 1, (unsigned)sdim, view ? "dummy" : "left UNWRITTEN"); }
        if (!view) continue;
        ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)view, VK_IMAGE_LAYOUT_GENERAL };
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[i], NULL, NULL };
    }
    nvmtl_enc78_count(E78C_WRITES, nw);
    pvkUpdateDescriptorSets(g_dev, nw, w, ncp, cp);
    return set;
}
static VkDescriptorSet nvmtl_snapshot_set_c(nvk_cmdbuf *c, uint32_t which, const nvk_pipeline *p)
{
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (!t || which > 1 || !nvmtl_enc78_on(NVMTL_E78_H3)) return nvmtl_snapshot_set_md_dims(c, which, p->stex_hi[which], NULL, p->tbany ? p->tbm[which] : NULL, p->stex_dim[which], VK_NULL_HANDLE, NULL);
    const uint64_t all[4] = { ~0ull, ~0ull, ~0ull, ~0ull };
    const int m2 = nvmtl_desc_mask_on();
    const uint64_t *pm = (m2 && p->bmask2_ok) ? p->bmask2 : (m2 && p->gmask2_ok && which < 2) ? p->gmask2[which]
                       : p->bmask_ok ? p->bmask : (p->gmask_ok && which < 2) ? p->gmask[which] : all;
    uint32_t hi = p->stex_hi[which];
    // A texture binding holds an image or, for a shader that reads a texel buffer there, a texel buffer (the layout's
    // descriptors are mutable). The last set can be bound again, or copied from, only by a pipeline that reads the same
    // bindings as texel buffers. WAS: any texel-buffer pipeline rebuilt its whole set for every draw (Sodium's terrain:
    // ~60k sets a second).
    static const uint64_t notb[4] = { 0, 0, 0, 0 };
    const uint64_t *tb = p->tbany ? p->tbm[which] : notb;
    const int sametb = !memcmp(t->lasttb[which], tb, sizeof notb);
    uint64_t dim_chg[NVMTL_BIND_WORDS] = { 0 };
    const int samedim = nvmtl_stex_dims_match(t->last_stex_dim[which], p->stex_dim[which], hi, dim_chg);
    int live = sametb && t->last[which] && !t->dirty[which] && t->last_idx[which] < c->nsets
               && (VkDescriptorSet)c->sets[t->last_idx[which]].set == t->last[which];
    if (live && samedim && hi <= t->last_hi[which]) {
        int covered = 1;
        for (int k = 0; k < 4; k++) if (pm[k] & ~t->lastw[which][k]) covered = 0;
        if (covered) {
            c->dyn_out[which] = t->lastdyn[which]; c->tab_out[which] = t->lasttab[which];
            nvmtl_enc78_count(E78C_SETREUSE, 1); return t->last[which];
        }
    }
    // Only buffer slots changed (Apple's GL rebinds its uniform bytes for every draw). A pipeline that reaches every
    // buffer through the address table (no buffer binding in its mask) still has all its descriptors in the last set;
    // what changed is the table. On the same table page that is a new dynamic offset, not a new set.
    const int was = sametb && samedim && t->last[which] && t->dirty[which] && t->last_idx[which] < c->nsets
                    && (VkDescriptorSet)c->sets[t->last_idx[which]].set == t->last[which];
    if (was && nvmtl_table_ubo() && hi <= t->last_hi[which] && !(pm[0] & 0xffffffffull)
        && nvmtl_sd_bind_only_buffers(t->chg[which])) {
        int covered = 1;
        for (int k = 0; k < 4; k++) if (pm[k] & ~t->lastw[which][k]) covered = 0;
        const int table = NVMTL_E78_HAS(pm, NVMTL_ADDRESS_BINDING);
        const nvmtl_address_page *page = (const nvmtl_address_page *)c->address_pages;
        const int samePage = !table || (t->lasttab[which] && page && (c->address_count % NVMTL_TABLES_PER_PAGE) != 0
                                        && (void *)page->buffer.buf == t->lasttab[which]);
        VkDescriptorBufferInfo ai;
        if (covered && samePage && (!table || !nvmtl_address_snapshot(c, which, &ai))) {
            if (table) t->lastdyn[which] = (uint32_t)ai.offset;
            t->dirty[which] = 0; memset(t->chg[which], 0, sizeof t->chg[which]);
            c->dyn_out[which] = t->lastdyn[which]; c->tab_out[which] = t->lasttab[which];
            nvmtl_enc78_count(E78C_SETREUSE, 1);
            return t->last[which];
        }
    }
    uint64_t m[4];
    for (int k = 0; k < 4; k++) m[k] = pm[k] | (live ? t->lastw[which][k] : 0);
    if (live && t->last_hi[which] > hi) hi = t->last_hi[which];
    VkDescriptorSet from = VK_NULL_HANDLE; uint64_t cm[NVMTL_BIND_WORDS] = { 0 };
    if (live && nvmtl_dirty_only_on()) {
        uint64_t merged_chg[NVMTL_BIND_WORDS];
        for (uint32_t k = 0; k < NVMTL_BIND_WORDS; k++) merged_chg[k] = t->chg[which][k] | dim_chg[k];
        from = t->last[which];
        nvmtl_sd_bind_copym(cm, t->lastw[which], t->last_hi[which], merged_chg);
    }
    VkDescriptorSet s = nvmtl_snapshot_set_md_dims(c, which, hi, m, p->tbany ? tb : NULL, p->stex_dim[which], from, from ? cm : NULL);
    if (!s) return s;
    t->last[which] = s; t->last_idx[which] = c->nsets - 1; t->last_hi[which] = hi; t->dirty[which] = 0;
    memcpy(t->lasttb[which], tb, sizeof notb);
    memcpy(t->last_stex_dim[which], p->stex_dim[which], sizeof t->last_stex_dim[which]);
    t->lastdyn[which] = c->dyn_out[which]; t->lasttab[which] = c->tab_out[which];
    memset(t->chg[which], 0, sizeof t->chg[which]);
    memcpy(t->lastw[which], m, sizeof m);
    nvmtl_enc78_count(E78C_SETNEW, 1);
    return s;
}

int nvmtl_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NBUF) { nvlog("bind buffer: index %u is outside [0,%d)", index, NVMTL_NBUF); return -1; }
    if (!b || !b->buf || offset >= b->size) { nvlog("bind buffer: offset %zu outside length %zu", offset, b ? b->size : 0); return -1; }
    int r = nvmtl_bind_slot(c, set, index, NVMTL_SLOT_BUF, b->buf, offset);
    if (!r) { nvmtl_bindtable *t = (nvmtl_bindtable *)c->table; nvmtl_slot *sl = &t->s[set][index]; uint64_t a = nvmtl_vk_buffer_address(b);
              if (sl->size != b->size || sl->address != a) t->dirty[set] = 1;
              sl->size = b->size; sl->address = a; }
    return r;
}
static int nvmtl_vk_bind_as(nvk_cmdbuf *c, uint32_t set, uint32_t index, const nvk_accel *as)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!c) return -1;
    if (index >= NVMTL_NBUF) { nvlog("bind acceleration structure: index %u is outside [0,%d)", index, NVMTL_NBUF); return -1; }
    if (nvmtl_vk_init() || !g_rt_desc) {
        nvlog("bind acceleration structure: ray-tracing acceleration-structure descriptor band is not active");
        return -1;
    }
    if (!as) return nvmtl_bind_slot(c, set, index, NVMTL_SLOT_NONE, NULL, 0);
    if (!as->as) { nvlog("bind acceleration structure: slot %u has no VkAccelerationStructureKHR (not built?)", index); return -1; }
    return nvmtl_bind_slot(c, set, index, NVMTL_SLOT_AS, as->as, 0);
}
int nvmtl_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap)
{
    if (!out || cap < 16) return 0;
    out[0] = 0;
    if (!c || !c->table) { snprintf(out, cap, " (no bind table)"); return 0; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    size_t n = 0, lim = cap - 8;
    int k = 0;
    for (int set = 0; set < 2; set++)
        for (int i = 0; i < NVMTL_NBUF; i++) {
            nvmtl_slot *s = &t->s[set][i];
            if (s->kind != NVMTL_SLOT_BUF) continue;
            int w = snprintf(out + n, lim - n, " %c%d 0x%llx+%zu/%zu", set ? 'f' : 'v', i,
                             (unsigned long long)s->address, s->off, s->size);
            if (w < 0 || (size_t)w >= lim - n) { out[n] = 0; snprintf(out + n, cap - n, " +more"); return k; }
            n += (size_t)w; k++;
        }
    if (!k) snprintf(out, cap, " (none)");
    return k;
}
// trace: the fragment set's texture and sampler slots 0-5 as the draw will read them (diagnostic)
void nvmtl_vk_trace_samplers(nvk_cmdbuf *c, char *out, size_t cap)
{
    if (!out || cap < 16) return;
    out[0] = 0;
    if (!c || !c->table) return;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    size_t n = 0;
    for (int i = 0; i < 6 && n + 40 < cap; i++) {
        const nvmtl_slot *tx = &t->s[1][NVMTL_NBUF + i], *sm = &t->s[1][NVMTL_NBUF + NVMTL_NTEX + i];
        n += (size_t)snprintf(out + n, cap - n, " t%d %p s%d %p", i, tx->kind ? tx->h : NULL, i, sm->kind ? sm->h : NULL);
    }
}
int nvmtl_vk_bind_texture(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_image *img)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NTEX) { nvlog("bind texture: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    return nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEX, img->view, 0);
}
int nvmtl_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NSAMP) { nvlog("bind sampler: index %u is outside [0,%d)", index, NVMTL_NSAMP); return -1; }
    return nvmtl_bind_slot(c, set, NVMTL_NBUF + NVMTL_NTEX + index, s ? NVMTL_SLOT_SAMP : NVMTL_SLOT_NONE, s ? s->s : NULL, 0);
}

int nvmtl_vk_sample_positions_backend(void) { return nvmtl_vk_init() == 0 && g_sample_locations; }
int nvmtl_vk_sample_positions_default(uint32_t count, nvmtl_sample_pattern *out)
{
    /* Without the programmable-position backend the hardware still draws the standard pattern, which is Metal's default.
       Apps read these positions and pass them back to setSamplePositions; returning nothing left their array
       uninitialised, the pass then failed validation and drew nothing (Chess). */
    if (nvmtl_vk_sample_positions_backend() && count != 1 && !(g_sample_props.sampleLocationSampleCounts & count)) return -1;
    return nvmtl_sample_default(count, out);
}
static VkSampleLocationsInfoEXT nvmtl_sample_info(const nvmtl_sample_pattern *p, VkSampleLocationEXT vk[8])
{
    for (uint32_t i = 0; i < p->count; ++i) vk[i] = (VkSampleLocationEXT){ nvmtl_sample_raster_coordinate(p->position[i].x), nvmtl_sample_raster_coordinate(p->position[i].y) };
    return (VkSampleLocationsInfoEXT){ VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, NULL,
        (VkSampleCountFlagBits)p->count, {1,1}, p->count, vk };
}

/*
 * Framebuffer fetch ([[color(n)]] reads, Apple's programmable blending): the translator gives each read colour attachment an
 * input attachment at set 3, binding 192+n. Every render pass in an app declares its colour attachments as input
 * attachments too (in GENERAL layout, with a self-dependency), so a pipeline that reads them stays compatible with every
 * other pipeline of the pass; a draw with such a pipeline binds set 3 to the open pass's colour views behind a by-region
 * barrier, so it reads what the earlier draws wrote. Blender's Eevee resolves its lighting that way on Apple GPUs (the
 * identity this driver answers with), and read nothing before: every lit surface came out black (#152). WindowServer keeps
 * its passes as they were (NVMTL_FBFETCH_WS=1 opts it in) until this is proven on the desktop; NVMTL_NO_FBFETCH=1 turns it off.
 */
#define NVMTL_FETCH_SET 3
#define NVMTL_FETCH_BINDING 192
static VkDescriptorSetLayout g_fetchLayout, g_emptyLayout;
static VkDescriptorPool g_fetchPools[64]; static unsigned g_nfetchPools;
static int nvmtl_fbfetch_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *off = getenv("NVMTL_NO_FBFETCH"), *ws = getenv("NVMTL_FBFETCH_WS");
        const int is_ws = getprogname() && !strcmp(getprogname(), "WindowServer");
        on = !(off && off[0] == '1') && (!is_ws || (ws && ws[0] == '1'));
        nvlog("vk: framebuffer fetch %s", on ? "ON - render passes declare their colour attachments as input attachments"
                                           : is_ws ? "off in WindowServer (NVMTL_FBFETCH_WS=1 opts in)" : "OFF (NVMTL_NO_FBFETCH=1)");
    }
    return on;
}
#define NVMTL_STENCIL_EMU_OFFSET 160u   /* the translator's native::stencil_export::STENCIL_EXPORT_PUSH_OFFSET */
/* the translator's stencil-export lowering: a push-constant block member at offset 160 (stencil emulation, see NVMTL_SEMU_DRAW) */
uint32_t nvmtl_spirv_stencil_emu(const void *code, size_t bytes)
{
    const uint32_t *w = (const uint32_t *)code; const size_t nw = bytes / 4;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 72 && wc == 5 && w[i + 3] == 35 && w[i + 4] == 160u) return 1;   // OpMemberDecorate .. Offset 160
        i += wc;
    }
    return 0;
}
uint32_t nvmtl_spirv_fetch_mask(const void *code, size_t bytes)
{
    const uint32_t *w = (const uint32_t *)code; const size_t nw = bytes / 4; uint32_t m = 0;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33 && w[i + 3] >= NVMTL_FETCH_BINDING && w[i + 3] < NVMTL_FETCH_BINDING + NVMTL_NCOL)
            m |= 1u << (w[i + 3] - NVMTL_FETCH_BINDING);
        i += wc;
    }
    return m;
}
static int nvmtl_fetch_layouts_locked(void)
{
    if (g_fetchLayout) return 0;
    VkDescriptorSetLayoutBinding fb[NVMTL_NCOL];
    for (uint32_t i = 0; i < NVMTL_NCOL; i++)
        fb[i] = (VkDescriptorSetLayoutBinding){ NVMTL_FETCH_BINDING + i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo fli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NCOL, fb };
    VkDescriptorSetLayoutCreateInfo eli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL };
    if (pvkCreateDescriptorSetLayout(g_dev, &fli, NULL, &g_fetchLayout) != VK_SUCCESS) { g_fetchLayout = VK_NULL_HANDLE; return -1; }
    if (pvkCreateDescriptorSetLayout(g_dev, &eli, NULL, &g_emptyLayout) != VK_SUCCESS) { g_emptyLayout = VK_NULL_HANDLE; return -1; }
    return 0;
}
static void nvmtl_fetch_barrier(nvk_cmdbuf *c)
{
    // what the earlier draws (or triangles) of this pass wrote is what the next one reads (the pass's self-dependency)
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
}
static VkDescriptorSet nvmtl_fetch_set(nvk_cmdbuf *c, uint32_t mask)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_desc_lock);
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    for (unsigned k = g_nfetchPools; k-- > 0 && r != VK_SUCCESS;) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[k], 1, &g_fetchLayout };
        pool = g_fetchPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
    }
    if (r != VK_SUCCESS && g_nfetchPools < 64) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, NVMTL_NCOL * 1024 };
        VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &ps };
        if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_fetchPools[g_nfetchPools]) == VK_SUCCESS) {
            pool = g_fetchPools[g_nfetchPools++];
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &g_fetchLayout };
            r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
        }
    }
    pthread_mutex_unlock(&g_desc_lock);
    if (r != VK_SUCCESS) return VK_NULL_HANDLE;
    if (c->nsets == c->capsets) {
        unsigned cap = c->capsets ? c->capsets * 2 : 64;
        nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
        if (!grown) { pthread_mutex_lock(&g_desc_lock); pvkFreeDescriptorSets(g_dev, pool, 1, &set); pthread_mutex_unlock(&g_desc_lock); return VK_NULL_HANDLE; }
        c->sets = grown; c->capsets = cap;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set };   // freed with the command buffer's other sets
    VkDescriptorImageInfo ii[NVMTL_NCOL]; VkWriteDescriptorSet w[NVMTL_NCOL]; uint32_t nw = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!(mask & (1u << i))) continue;
        // A [[color(n)]] the pass has no attachment for reads the zeroed dummy image (Metal leaves that read undefined).
        // Core Animation's fragment shaders declare color(0), color(1) and color(2) and draw in passes with one colour
        // attachment: refusing those draws dropped every background fill, so in Terminal cleared screens, erased lines
        // and backspaced letters stayed on screen (2.1.0, which added framebuffer fetch).
        void *view = c->fetchview[i] ? c->fetchview[i] : g_dummyImg.view;
        if (!view) return VK_NULL_HANDLE;
        ii[nw] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)view,
                                          c->fetchview[i] ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        w[nw] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_FETCH_BINDING + i, 0, 1,
                                        VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii[nw], NULL, NULL };
        nw++;
    }
    if (nw) pvkUpdateDescriptorSets(g_dev, nw, w, 0, NULL);
    return set;
}

/* With framebuffer fetch off (the WindowServer default) a fragment shader that reads [[color(n)]] still has the input
 * attachment descriptors at set 3, and nothing was bound there: the read was undefined. Core Animation's uber fragment
 * shader reads color(0..2) at its entry, so every compositor pass that uses it depends on that read. One set, made once,
 * points every binding at the zeroed dummy image, the same image a fetch pass uses for an attachment it does not have. */
static VkDescriptorSet nvmtl_fetch_zero_set(void)
{
    static VkDescriptorSet zero;
    if (zero) return zero;
    if (!g_dummyImg.view) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_desc_lock);
    if (!zero && !nvmtl_fetch_layouts_locked()) {
        VkDescriptorSet set = VK_NULL_HANDLE; VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
        for (unsigned k = g_nfetchPools; k-- > 0 && r != VK_SUCCESS;) {
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[k], 1, &g_fetchLayout };
            r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
        }
        if (r != VK_SUCCESS && g_nfetchPools < 64) {
            VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, NVMTL_NCOL * 1024 };
            VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &ps };
            if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_fetchPools[g_nfetchPools]) == VK_SUCCESS) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[g_nfetchPools++], 1, &g_fetchLayout };
                r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
            }
        }
        if (r == VK_SUCCESS) {
            VkDescriptorImageInfo ii[NVMTL_NCOL]; VkWriteDescriptorSet w[NVMTL_NCOL];
            for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
                ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                w[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_FETCH_BINDING + i, 0, 1, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii[i], NULL, NULL };
            }
            pvkUpdateDescriptorSets(g_dev, NVMTL_NCOL, w, 0, NULL);
            zero = set;
            nvlog("vk: framebuffer fetch is off and a pipeline reads [[color(n)]] - those reads see the dummy image, not an unbound descriptor");
        }
    }
    pthread_mutex_unlock(&g_desc_lock);
    return zero;
}

static void nvmtl_bind_graphics_sets(nvk_cmdbuf *c, VkPipelineLayout layout, uint32_t count,
                                    const VkDescriptorSet *sets, uint32_t offset_count, const uint32_t *offsets)
{
    int same = c->graphics_layout == (void *)layout && c->graphics_set_count == count
        && c->graphics_offset_count == offset_count;
    for (uint32_t i = 0; same && i < count; i++) same = c->graphics_sets[i] == (void *)sets[i];
    for (uint32_t i = 0; same && i < offset_count; i++) same = c->graphics_offsets[i] == offsets[i];
    if (same) return;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, count, sets, offset_count, offsets);
    c->graphics_layout = (void *)layout; c->graphics_set_count = count; c->graphics_offset_count = offset_count;
    for (uint32_t i = 0; i < count; i++) c->graphics_sets[i] = (void *)sets[i];
    for (uint32_t i = 0; i < offset_count; i++) c->graphics_offsets[i] = offsets[i];
}

void nvmtl_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    if (g_sample_locations && c->sample_pattern.count)
        pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
                           NVMTL_SAMPLE_POSITION_BYTES, c->sample_pattern.position);
    nvmtl_bind_graphics_sets(c, (VkPipelineLayout)p->layout, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->dyn_out);
    c->semu_layout = p->stencil_emu ? p->layout : NULL;
    c->fetch_draw = 0;
    if (p->skip_draws) { c->nobind = 1; return; }
    if (p->fetch_zero) {
        VkDescriptorSet zs = nvmtl_fetch_zero_set();
        if (zs) pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)p->layout, NVMTL_FETCH_SET, 1, &zs, 0, NULL);
        else { static int said; if (said++ < 4) nvlog("vk: no descriptor set for the [[color(n)]] reads of a pipeline with fetch off - they stay undefined"); }
    }
    if (p->fetch_mask && c->in_rp) {
        VkDescriptorSet fs = nvmtl_fetch_set(c, p->fetch_mask);
        if (!fs) { static int said; if (said++ < 4) nvlog("vk: framebuffer fetch set could not be made (mask 0x%x) - this draw is skipped", p->fetch_mask); c->nobind = 1; return; }
        pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)p->layout, NVMTL_FETCH_SET, 1, &fs, 0, NULL);
        nvmtl_fetch_barrier(c);
        c->fetch_draw = 1;
    }
}

#define NVMTL_DEPTH_USAGE (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | \
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
int nvmtl_vk_depth_create(uint32_t w, uint32_t h, nvk_image *out)
{
    return nvmtl_vk_depth_create_ex(w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, out);
}
int nvmtl_vk_depth_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_image *out)
{ return nvmtl_vk_depth_create_ms(w, h, vkfmt, aspect, 1, out); }
int nvmtl_vk_depth_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, nvk_image *out)
{ return nvmtl_vk_depth_create_full(w, h, vkfmt, aspect, samples, samples > 1 ? 4u : 2u, 1u, 1u, out); }
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out);
int nvmtl_vk_depth_create_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_depth_create_full_lifetime_body(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out)
{
    if (nvmtl_vk_init()) return -1;
    if (!layers) layers = 1;
    if (!mips) mips = 1;
    if (mtl_type == 5 && layers != 6) layers = 6;
    const int cube = mtl_type == 5 || mtl_type == 6;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = 4; out->samples = samples > 1 ? samples : 1;
    out->mtl_type = mtl_type == 3 || cube || mtl_type == 8 ? mtl_type : (samples > 1 ? 4 : 2); out->layers = layers; out->mips = mips;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, mips, layers, (VkSampleCountFlagBits)out->samples, VK_IMAGE_TILING_OPTIMAL,
        NVMTL_DEPTH_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "depth"), "vkAllocateMemory(depth)");
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(depth)");
    VkImageViewType vt = out->mtl_type == 3 || out->mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : out->mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE
                       : out->mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, vt,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, mips, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(depth)");
    return 0;
}

void nvmtl_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    c->depth_write = write;
    pvkCmdSetDepthTestEnable(c->cb, test ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthWriteEnable(c->cb, write ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthCompareOp(c->cb, (VkCompareOp)compare);
}

int nvmtl_vk_pipeline_create_depth(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex(vs, vn, fs, fn, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, hasDepth, out);
}
int nvmtl_vk_pipeline_create_ex(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex2(vs, vn, fs, fn, vkfmt, hasDepth ? VK_FORMAT_D32_SFLOAT : 0, out);
}
#include "nvmtl_physical_bounds.h"
#include "nvmtl_independent_helpers.h"
static NSData *nvmtl_safe_physical_shader(const void *data, size_t len) {
    if (len % sizeof(uint32_t)) { nvlog("physical bounds: malformed shader size"); return nil; }
    NSMutableData *result = [NSMutableData dataWithBytes:data length:len];
    int n = nvmtl_relax_physical_bounds(result.mutableBytes, len / sizeof(uint32_t));
    if (n < 0) { nvlog("physical bounds: malformed shader or allocation failure"); return nil; }
    if (n) nvlog("physical bounds: relaxed %d allocation-relative access chains", n);
    return nvmtl_independent_helpers(result);
}
#include "nvmtl_readonly_metadata.h"
static int nvmtl_align_guard_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_ALIGN_GUARD"); on = !(e && e[0] == '1');
        nvlog("align guard: %s (NVMTL_NO_ALIGN_GUARD=%s, translator %s)", on ? "ON - a misaligned binding runs the SAFE module, as Apple runs it" : "OFF",
              e ? e : "unset", xlate_lower_ex ? "reports promises" : "has NO nvmtl_lower_buffer_addresses_ex - guard inert"); }
    return on;
}
static _Atomic unsigned long long g_ag_render_safe, g_ag_untraceable, g_ag_guarded, g_ag_switched;
static int nvmtl_spirv_ssbo_table(const void *spv, size_t n)
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    uint32_t tid = 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 71 && len >= 4 && w[i + 2] == 33 && w[i + 3] == 640) tid = w[i + 1];
        i += len; }
    if (!tid) return 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 59 && len >= 4 && w[i + 2] == tid) return w[i + 3] == 12;
        i += len; }
    return 0;
}
static _Atomic unsigned long long g_g1_refused;
static _Atomic unsigned long long g_ag_cache_hit, g_ag_cache_miss, g_ag_cache_stored, g_ag_cache_bad;
static NSData *nvmtl_address_shader_g0(const void *data, size_t len, uint32_t flags, uint32_t *info);
static NSData *nvmtl_address_shader_g_uncached(const void *data, size_t len, uint32_t flags, uint32_t *info);

/* In-process memo shared by every address-lowering caller, keyed by pass flags
 * and raw SPIR-V.  It keeps a warm reconfiguration at the cost of two dictionary
 * lookups instead of a lowering pass, and a nil result is memoized too. */
static NSMutableDictionary *g_ag_memo;
static pthread_mutex_t g_ag_memo_lk = PTHREAD_MUTEX_INITIALIZER;
static int nvmtl_ag_memo_lookup(const void *data, size_t len, uint32_t flags, uint32_t *info, NSData **out) {
    NSMutableData *key = [NSMutableData dataWithBytes:&flags length:sizeof flags];
    [key appendBytes:data length:len];
    pthread_mutex_lock(&g_ag_memo_lk);
    NSArray *hit = g_ag_memo[key];
    pthread_mutex_unlock(&g_ag_memo_lk);
    if (!hit) return 0;
    if (info) memcpy(info, [hit[1] bytes], 4 * sizeof *info);
    if (out) *out = hit[0] == (id)[NSNull null] ? nil : hit[0];
    return 1;
}
static void nvmtl_ag_memo_store(const void *data, size_t len, uint32_t flags, const uint32_t info[4], NSData *d) {
    NSMutableData *key = [NSMutableData dataWithBytes:&flags length:sizeof flags];
    [key appendBytes:data length:len];
    pthread_mutex_lock(&g_ag_memo_lk);
    if (!g_ag_memo || g_ag_memo.count >= 4096) g_ag_memo = [NSMutableDictionary new];
    g_ag_memo[key] = @[d ?: (id)[NSNull null], [NSData dataWithBytes:info length:4 * sizeof *info]];
    pthread_mutex_unlock(&g_ag_memo_lk);
}
static NSData *nvmtl_address_shader_g(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    NSData *hit = nil;
    if (nvmtl_ag_memo_lookup(data, len, flags, info, &hit)) return hit;
    uint32_t got[4] = {0};
    NSData *d = nvmtl_address_shader_g_uncached(data, len, flags, got);
    if (info) memcpy(info, got, sizeof got);
    nvmtl_ag_memo_store(data, len, flags, got, d);
    return d;
}
static NSData *nvmtl_address_shader_g_uncached(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    NSData *d = nvmtl_address_shader_g0(data, len, flags, info);
    if (d && nvmtl_table_ubo() && nvmtl_spirv_ssbo_table(d.bytes, d.length)) {
        const unsigned long long k = atomic_fetch_add(&g_g1_refused, 1) + 1;
        if (k <= 16 || !(k & (k - 1))) nvlog("G1: a module still declares a STORAGE-buffer table at 640 while the table is Uniform - REFUSED (%llu so far; NVMTL_TABLE_SSBO=1 restores it)", k);
        return nil;
    }
    return d;
}
static NSData *nvmtl_address_shader_g0(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    if (info) memset(info, 0, 4 * sizeof *info);
    __attribute__((objc_precise_lifetime)) NSData *prepared = nvmtl_preserve_readonly_metadata([NSData dataWithBytes:data length:len]);
    data = prepared.bytes; len = prepared.length;
    static unsigned said;
    if (!nvmtl_xlate_ready() || !xlate_lower || !xlate_free) {
        if (said++ < 40) nvlog("address lowering UNAVAILABLE (translator exports no nvmtl_lower_buffer_addresses): shader kept as-is");
        return nvmtl_safe_physical_shader(data, len);
    }
    uint8_t *out = NULL; size_t n = 0; char err[512] = {0};
    const int ubo = nvmtl_table_ubo();
    const int ex = xlate_lower_ex && (nvmtl_align_guard_on() || ubo);
    if (ex ? xlate_lower_ex(data, len, flags | (ubo ? 2u : 0u), &out, &n, info, err, sizeof err) : xlate_lower(data, len, &out, &n, err, sizeof err)) {
        if (info) memset(info, 0, 4 * sizeof *info);
        if (said++ < 40) nvlog("address lowering REFUSED, shader kept as-is: %s", err);
        return nvmtl_safe_physical_shader(data, len);
    }
    if (info && !nvmtl_align_guard_on()) memset(info, 0, 4 * sizeof *info);
    NSData *result = nvmtl_safe_physical_shader(out, n); xlate_free(out, n); return result;
}

/* ---- Persistent align-guard (lowered) cache -------------------------------
 *
 * The dominant cold-boot cost is nvmtl_lower_buffer_addresses_ex over every
 * render module.  Its result is deterministic for a given raw module, pass
 * flags and translator build, so it is stored beside the SPIR-V stage cache as
 * an NVC1 record (kind LOWERED: 16-byte align diagnostic header + final
 * SPIR-V).  A hit costs one bounded file read, a SHA-256, the structural
 * SPIR-V walk and the G1 check - no lowering call.  The render path stores the
 * single combined result (pass 0, plus pass 1 when the module was built SAFE)
 * under "ag_render_v1"; direct callers such as compute use "ag_g_v1" + flags.
 */
static int nvmtl_lower_cache_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_DISABLE_LOWER_CACHE");
        on = !(e && e[0] == '1');
        if (!on) nvlog("ag cache: DISABLED by NVMTL_DISABLE_LOWER_CACHE=1");
    }
    return on;
}
static int nvmtl_lower_cache_usable(void) {
    return nvmtl_lower_cache_on() && nvmtl_xlate_ready() && xlate_lower != NULL;
}
static uint32_t nvmtl_lowered_env_bits(void) {
    uint32_t b = 0;
    if (nvmtl_table_ubo()) b |= NVMTL_LOWERED_ENV_UBO;
    if (nvmtl_align_guard_on()) b |= NVMTL_LOWERED_ENV_ALIGN_GUARD;
    if (xlate_lower_ex) b |= NVMTL_LOWERED_ENV_LOWER_EX;
    if (nvmtl_xlate_ready()) b |= NVMTL_LOWERED_ENV_XLATE_READY;
    return b;
}
static NSString *nvmtl_lowered_path(const char *domain, uint32_t flags, const void *data, size_t len) {
    nvmtl_lowered_key_inputs in;
    memset(&in, 0, sizeof in);
    in.flags = flags;
    in.env_bits = nvmtl_lowered_env_bits();
    in.domain = domain;
    in.xlate_tag = gXlateTag;
    in.input = data;
    in.input_len = len;
    uint8_t key[CC_SHA256_DIGEST_LENGTH];
    if (nvmtl_lowered_key(&in, key) != 0) return nil;
    return nvmtl_lowcache_path("ag1", key, gXlateTag, "nvc1");
}
static void nvmtl_ag_cache_miss_note(const char *why, NSString *path) {
    const unsigned long long k = atomic_fetch_add(&g_ag_cache_miss, 1) + 1;
    if (k <= 8 || !(k & (k - 1)))
        nvlog("ag cache: miss %s%s [%llu hit, %llu miss, %llu stored]", why ? why : "",
              path ? path.lastPathComponent.UTF8String : "", g_ag_cache_hit, g_ag_cache_miss, g_ag_cache_stored);
}
static NSData *nvmtl_lowered_load(const char *domain, uint32_t flags, const void *data, size_t len, uint32_t info[4]) {
    if (!nvmtl_lower_cache_usable()) return nil;
    NSString *path = nvmtl_lowered_path(domain, flags, data, len);
    if (!path) return nil;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    size_t rawlen = 0;
    uint8_t *raw = nvmtl_cache_read_file(path.fileSystemRepresentation,
                                         NVMTL_CACHE_LOWERED_MAX_BYTES + NVMTL_CACHE_HEADER_BYTES, &rawlen);
    if (!raw) { nvmtl_ag_cache_miss_note("absent ", path); return nil; }
    const uint8_t *payload = NULL; size_t payload_len = 0;
    const int rc = nvmtl_cache_decode(raw, rawlen, NVMTL_CACHE_LOWERED_MAX_BYTES,
                                      NVMTL_CACHE_KIND_LOWERED, &payload, &payload_len);
    if (rc != NVMTL_CACHE_OK) {
        free(raw);
        const unsigned long long k = atomic_fetch_add(&g_ag_cache_bad, 1) + 1;
        if (k <= 8 || !(k & (k - 1))) nvlog("ag cache: rejected %s: %s", path.lastPathComponent.UTF8String, nvmtl_cache_errstr(rc));
        nvmtl_ag_cache_miss_note("rejected ", path);
        return nil;
    }
    const uint8_t *spv = NULL; size_t spvn = 0; uint32_t got[4] = {0};
    if (nvmtl_lowered_payload_decode(payload, payload_len, got, &spv, &spvn) != 0) {
        free(raw);
        const unsigned long long k = atomic_fetch_add(&g_ag_cache_bad, 1) + 1;
        if (k <= 8 || !(k & (k - 1))) nvlog("ag cache: rejected %s: bad align header or not a whole SPIR-V module", path.lastPathComponent.UTF8String);
        nvmtl_ag_cache_miss_note("rejected ", path);
        return nil;
    }
    if (nvmtl_table_ubo() && nvmtl_spirv_ssbo_table(spv, spvn)) {
        free(raw);
        const unsigned long long k = atomic_fetch_add(&g_g1_refused, 1) + 1;
        if (k <= 16 || !(k & (k - 1))) nvlog("G1: cached module still declares a STORAGE-buffer table at 640 while the table is Uniform - REFUSED (%llu so far; NVMTL_TABLE_SSBO=1 restores it)", k);
        nvmtl_ag_cache_miss_note("G1 ", path);
        return nil;
    }
    NSData *d = [NSData dataWithBytes:spv length:spvn];
    free(raw);
    if (!d.length) return nil;
    if (info) memcpy(info, got, sizeof got);
    nvmtl_cache_touch(path.fileSystemRepresentation);
    const unsigned long long k = atomic_fetch_add(&g_ag_cache_hit, 1) + 1;
    if (k <= 8 || !(k & (k - 1)))
        nvlog("ag cache: HIT %s %s %lu B %.2f ms [%llu hit, %llu miss, %llu stored]", domain,
              path.lastPathComponent.UTF8String, (unsigned long)spvn,
              (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6,
              g_ag_cache_hit, g_ag_cache_miss, g_ag_cache_stored);
    return d;
}
static void nvmtl_lowered_store(const char *domain, uint32_t flags, const void *data, size_t len,
                                const uint32_t info[4], NSData *d) {
    if (!d || !nvmtl_lower_cache_usable()) return;
    if (d.length > NVMTL_CACHE_LOWERED_MAX_BYTES - NVMTL_LOWERED_HEADER_BYTES) {
        static _Atomic unsigned said;
        if (atomic_fetch_add(&said, 1) < 4)
            nvlog("ag cache: NOT stored, %lu B over the %u B bound", (unsigned long)d.length,
                  NVMTL_CACHE_LOWERED_MAX_BYTES - NVMTL_LOWERED_HEADER_BYTES);
        return;
    }
    NSString *path = nvmtl_lowered_path(domain, flags, data, len);
    if (!path) return;
    const size_t need = NVMTL_LOWERED_HEADER_BYTES + d.length;
    NSMutableData *payload = [NSMutableData dataWithLength:need];
    if (!payload) return;
    if (nvmtl_lowered_payload_encode(payload.mutableBytes, need, info, d.bytes, d.length) != 0) return;
    if (!nvmtl_lowcache_store_blob(payload, path, NVMTL_CACHE_KIND_LOWERED)) return;
    const unsigned long long k = atomic_fetch_add(&g_ag_cache_stored, 1) + 1;
    if (k <= 8 || !(k & (k - 1)))
        nvlog("ag cache: stored %s %s %lu B [%llu hit, %llu miss, %llu stored]", domain,
              path.lastPathComponent.UTF8String, (unsigned long)d.length,
              g_ag_cache_hit, g_ag_cache_miss, g_ag_cache_stored);
}
static void nvmtl_ag_note_safe(const uint32_t info[4]) {
    if (!(info[0] || info[2])) return;
    const unsigned long long k = atomic_fetch_add(&g_ag_render_safe, 1) + 1;
    if (!(k & (k - 1))) nvlog("align guard: %llu render module(s) built SAFE - %u access(es) rested on a promised %u-byte alignment (bindings %#x%s)",
                              k, info[3], info[1], info[0], info[2] ? ", untraceable" : "");
}
/* The combined render result is pass 0's lowered module, or pass 1's SAFE
 * module when pass 0 reported a promised alignment.  It is memoized separately
 * from nvmtl_address_shader_g so a disk hit needs no second lowering pass. */
static NSMutableDictionary *g_ag_render_memo;
static pthread_mutex_t g_ag_render_lk = PTHREAD_MUTEX_INITIALIZER;
static int nvmtl_ag_render_lookup(const void *data, size_t len, uint32_t info[4], NSData **out) {
    NSData *key = [NSData dataWithBytes:data length:len];
    pthread_mutex_lock(&g_ag_render_lk);
    NSArray *hit = g_ag_render_memo[key];
    pthread_mutex_unlock(&g_ag_render_lk);
    if (!hit) return 0;
    if (info) memcpy(info, [hit[1] bytes], 4 * sizeof *info);
    if (out) *out = hit[0] == (id)[NSNull null] ? nil : hit[0];
    return 1;
}
static void nvmtl_ag_render_store(const void *data, size_t len, const uint32_t info[4], NSData *d) {
    NSData *key = [NSData dataWithBytes:data length:len];
    pthread_mutex_lock(&g_ag_render_lk);
    if (!g_ag_render_memo || g_ag_render_memo.count >= 4096) g_ag_render_memo = [NSMutableDictionary new];
    g_ag_render_memo[key] = @[d ?: (id)[NSNull null], [NSData dataWithBytes:info length:4 * sizeof *info]];
    pthread_mutex_unlock(&g_ag_render_lk);
}
static NSData *nvmtl_address_shader(const void *data, size_t len) {
    uint32_t info[4] = {0};
    NSData *memo = nil;
    if (nvmtl_ag_render_lookup(data, len, info, &memo)) {
        nvmtl_ag_note_safe(info);
        return memo;
    }
    if (nvmtl_lower_cache_usable()) {
        NSData *hit = nvmtl_lowered_load("ag_render_v1", 0, data, len, info);
        if (hit) {
            nvmtl_ag_note_safe(info);
            nvmtl_ag_render_store(data, len, info, hit);
            return hit;
        }
    }
    NSData *d = nvmtl_address_shader_g(data, len, 0, info);
    if (d && (info[0] || info[2])) {
        nvmtl_ag_note_safe(info);
        d = nvmtl_address_shader_g(data, len, 1, NULL);
    }
    if (d) nvmtl_lowered_store("ag_render_v1", 0, data, len, info, d);
    nvmtl_ag_render_store(data, len, info, d);
    return d;
}
/* Direct (flag-carrying) caller path, used by compute: same on-disk guarantee
 * under "ag_g_v1" + flags. */
static NSData *nvmtl_address_shader_g_persist(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    NSData *memo = nil; uint32_t got[4] = {0};
    if (nvmtl_ag_memo_lookup(data, len, flags, got, &memo)) {
        if (info) memcpy(info, got, sizeof got);
        return memo;
    }
    if (nvmtl_lower_cache_usable()) {
        NSData *hit = nvmtl_lowered_load("ag_g_v1", flags, data, len, got);
        if (hit) {
            if (info) memcpy(info, got, sizeof got);
            nvmtl_ag_memo_store(data, len, flags, got, hit);
            return hit;
        }
    }
    NSData *d = nvmtl_address_shader_g(data, len, flags, got);
    if (info) memcpy(info, got, sizeof got);
    if (d) nvmtl_lowered_store("ag_g_v1", flags, data, len, got, d);
    return d;
}
int nvmtl_vk_pipeline_create_ex2(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_blend(vs, vn, fs, fn, vkfmt, depthfmt, NULL, out);
}
static void nvmtl_spv_input_kinds(const void *spv, size_t n, uint8_t kind[32])
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4; memset(kind, 0, 32);
    if (nw < 5 || w[0] != 0x07230203u) return;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return;
    uint8_t *tk = calloc(bound, 1), *loc = calloc(bound, 1);
    if (tk && loc) for (size_t i = 5; i < nw; ) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) break;
        const uint32_t *a = w + i + 1;
        if (op == 71 && len >= 4 && a[0] < bound && a[1] == 30 && a[2] < 32) loc[a[0]] = (uint8_t)(a[2] + 1);
        else if (op == 22 && len >= 3 && a[0] < bound) tk[a[0]] = 1;
        else if (op == 21 && len >= 4 && a[0] < bound) tk[a[0]] = a[2] ? 2 : 3;
        else if (op == 23 && len >= 4 && a[0] < bound && a[1] < bound) tk[a[0]] = tk[a[1]];
        else if (op == 32 && len >= 4 && a[0] < bound && a[2] < bound) tk[a[0]] = tk[a[2]];
        else if (op == 59 && len >= 4 && a[0] < bound && a[1] < bound && a[2] == 1 && loc[a[1]]) kind[loc[a[1]] - 1] = tk[a[0]] ? tk[a[0]] : 1;
        i += len;
    }
    free(tk); free(loc);
}
static int nvmtl_vk_format_is_vertex(VkFormat f)
{
    static void (*fp)(VkPhysicalDevice, VkFormat, VkFormatProperties *); static int tried;
    if (!tried) { tried = 1; fp = (void (*)(VkPhysicalDevice, VkFormat, VkFormatProperties *))pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
                  if (!fp) nvlog("G16 vk: vkGetPhysicalDeviceFormatProperties is missing — vertex formats are taken on trust"); }
    if (!fp) return 1;
    VkFormatProperties p; memset(&p, 0, sizeof p); fp(g_pdev, f, &p);
    return (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}
_Static_assert(VK_FORMAT_R8G8_UINT - 2 == VK_FORMAT_R8G8_USCALED && VK_FORMAT_R8G8_SINT - 2 == VK_FORMAT_R8G8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R8_UINT - 2 == VK_FORMAT_R8_USCALED && VK_FORMAT_R8G8B8A8_SINT - 2 == VK_FORMAT_R8G8B8A8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R16_UINT - 2 == VK_FORMAT_R16_USCALED && VK_FORMAT_R16G16B16A16_SINT - 2 == VK_FORMAT_R16G16B16A16_SSCALED, "INT-2 = SCALED (16-bit)");
_Static_assert(VK_FORMAT_R8G8B8_UNORM + 14 == VK_FORMAT_R8G8B8A8_UNORM && VK_FORMAT_R8G8B8_SINT + 14 == VK_FORMAT_R8G8B8A8_SINT, "RGB8+14 = RGBA8");
_Static_assert(VK_FORMAT_R16G16B16_UNORM + 7 == VK_FORMAT_R16G16B16A16_UNORM && VK_FORMAT_R16G16B16_SFLOAT + 7 == VK_FORMAT_R16G16B16A16_SFLOAT, "RGB16+7 = RGBA16");
static VkFormat nvmtl_vertex_vkformat(uint32_t mtl, int kind)
{
    static const struct { uint8_t mtl, isint; VkFormat vk; } T[] = {
        { 1, 1, VK_FORMAT_R8G8_UINT }, { 2, 1, VK_FORMAT_R8G8B8_UINT }, { 3, 1, VK_FORMAT_R8G8B8A8_UINT },
        { 4, 1, VK_FORMAT_R8G8_SINT }, { 5, 1, VK_FORMAT_R8G8B8_SINT }, { 6, 1, VK_FORMAT_R8G8B8A8_SINT },
        { 7, 0, VK_FORMAT_R8G8_UNORM }, { 8, 0, VK_FORMAT_R8G8B8_UNORM }, { 9, 0, VK_FORMAT_R8G8B8A8_UNORM },
        { 10, 0, VK_FORMAT_R8G8_SNORM }, { 11, 0, VK_FORMAT_R8G8B8_SNORM }, { 12, 0, VK_FORMAT_R8G8B8A8_SNORM },
        { 13, 1, VK_FORMAT_R16G16_UINT }, { 14, 1, VK_FORMAT_R16G16B16_UINT }, { 15, 1, VK_FORMAT_R16G16B16A16_UINT },
        { 16, 1, VK_FORMAT_R16G16_SINT }, { 17, 1, VK_FORMAT_R16G16B16_SINT }, { 18, 1, VK_FORMAT_R16G16B16A16_SINT },
        { 19, 0, VK_FORMAT_R16G16_UNORM }, { 20, 0, VK_FORMAT_R16G16B16_UNORM }, { 21, 0, VK_FORMAT_R16G16B16A16_UNORM },
        { 22, 0, VK_FORMAT_R16G16_SNORM }, { 23, 0, VK_FORMAT_R16G16B16_SNORM }, { 24, 0, VK_FORMAT_R16G16B16A16_SNORM },
        { 25, 0, VK_FORMAT_R16G16_SFLOAT }, { 26, 0, VK_FORMAT_R16G16B16_SFLOAT }, { 27, 0, VK_FORMAT_R16G16B16A16_SFLOAT },
        { 28, 0, VK_FORMAT_R32_SFLOAT }, { 29, 0, VK_FORMAT_R32G32_SFLOAT }, { 30, 0, VK_FORMAT_R32G32B32_SFLOAT }, { 31, 0, VK_FORMAT_R32G32B32A32_SFLOAT },
        { 32, 2, VK_FORMAT_R32_SINT }, { 33, 2, VK_FORMAT_R32G32_SINT }, { 34, 2, VK_FORMAT_R32G32B32_SINT }, { 35, 2, VK_FORMAT_R32G32B32A32_SINT },
        { 36, 2, VK_FORMAT_R32_UINT }, { 37, 2, VK_FORMAT_R32G32_UINT }, { 38, 2, VK_FORMAT_R32G32B32_UINT }, { 39, 2, VK_FORMAT_R32G32B32A32_UINT },
        { 40, 0, VK_FORMAT_A2B10G10R10_SNORM_PACK32 }, { 41, 0, VK_FORMAT_A2B10G10R10_UNORM_PACK32 }, { 42, 0, VK_FORMAT_B8G8R8A8_UNORM },
        { 45, 1, VK_FORMAT_R8_UINT }, { 46, 1, VK_FORMAT_R8_SINT }, { 47, 0, VK_FORMAT_R8_UNORM }, { 48, 0, VK_FORMAT_R8_SNORM },
        { 49, 1, VK_FORMAT_R16_UINT }, { 50, 1, VK_FORMAT_R16_SINT }, { 51, 0, VK_FORMAT_R16_UNORM }, { 52, 0, VK_FORMAT_R16_SNORM },
        { 53, 0, VK_FORMAT_R16_SFLOAT }, { 54, 0, VK_FORMAT_B10G11R11_UFLOAT_PACK32 }, { 55, 0, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 } };
    VkFormat v = VK_FORMAT_UNDEFINED; int isint = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) if (T[i].mtl == mtl) { v = T[i].vk; isint = T[i].isint; break; }
    if (v == VK_FORMAT_UNDEFINED) return v;
    if (isint == 1 && kind == 1) v = (VkFormat)(v - 2);
    else if (isint == 2 && kind == 1) { static int said; if (said++ < 4) nvlog("G16 vertex format %u: a 32-bit integer read as float has no Vulkan format — bound as integer, values will be WRONG", mtl); }
    if (!nvmtl_vk_format_is_vertex(v)) {
        VkFormat wide = (v >= VK_FORMAT_R8G8B8_UNORM && v <= VK_FORMAT_R8G8B8_SINT) ? (VkFormat)(v + 14)
                      : (v >= VK_FORMAT_R16G16B16_UNORM && v <= VK_FORMAT_R16G16B16_SFLOAT) ? (VkFormat)(v + 7) : VK_FORMAT_UNDEFINED;
        if (wide != VK_FORMAT_UNDEFINED && nvmtl_vk_format_is_vertex(wide)) return wide;
        nvlog("G16 vertex format %u -> VkFormat %d is not a vertex-buffer format on this device", mtl, (int)v); return VK_FORMAT_UNDEFINED;
    }
    return v;
}
static int nvmtl_vertex_input_build(const nvk_vertex_input *vin, const void *vs, size_t vn, VkVertexInputBindingDescription *vib, uint32_t *nvib,
                                    VkVertexInputAttributeDescription *via, uint32_t *nvia, VkVertexInputBindingDivisorDescriptionKHR *vdiv,
                                    uint32_t *ndiv, uint32_t *mask, uint32_t *dyn, uint32_t stv[32])
{
    *nvib = *nvia = *ndiv = *mask = *dyn = 0; memset(stv, 0, 32 * sizeof *stv);
    uint8_t kind[32]; nvmtl_spv_input_kinds(vs, vn, kind);
    uint32_t described = 0;
    for (uint32_t k = 0; vin && k < vin->nattr && k < NVMTL_NVIN; k++) {
        uint32_t loc = vin->attr[k].location, buf = vin->attr[k].buffer;
        if (loc >= NVMTL_NVIN || buf >= NVMTL_NVIN) { nvlog("G16 pipeline: vertex attribute %u / buffer %u is outside [0,%d)", loc, buf, NVMTL_NVIN); return -1; }
        described |= 1u << loc;
        if (!kind[loc]) continue;
        VkFormat f = nvmtl_vertex_vkformat(vin->attr[k].mtlfmt, kind[loc]);
        if (f == VK_FORMAT_UNDEFINED) { nvlog("G16 pipeline: MTLVertexFormat %u at attribute %u is not carried", vin->attr[k].mtlfmt, loc); return -1; }
        via[*nvia] = (VkVertexInputAttributeDescription){ loc, buf, f, vin->attr[k].offset }; (*nvia)++;
        if (*mask & (1u << buf)) continue;
        *mask |= 1u << buf;
        uint32_t step = vin->layout[buf].step, stride = step == 0 ? 0 : vin->layout[buf].stride;
        if (stride == NVMTL_STRIDE_DYNAMIC) { *dyn |= 1u << buf; stride = 0; }
        stv[buf] = stride;
        if (step > 2) { nvlog("G16 pipeline: vertex step function %u (per patch) is tessellation — not carried", step); return -1; }
        const uint32_t rate = vin->layout[buf].rate;
        if (step == 2 && rate != 1) {
            if (g_divisor && rate && rate <= g_max_divisor) vdiv[(*ndiv)++] = (VkVertexInputBindingDivisorDescriptionKHR){ buf, rate };
            else { static int said; if (said++ < 4) nvlog("G16 pipeline: per-instance step rate %u needs VK_KHR_vertex_attribute_divisor "
                "(%s) — stepping once per instance", rate, g_divisor ? "beyond its limit" : "absent"); }
        }
        vib[*nvib] = (VkVertexInputBindingDescription){ buf, stride, step == 2 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX }; (*nvib)++;
    }
    for (uint32_t l = 0; l < NVMTL_NVIN; l++) if (kind[l] && !(described & (1u << l))) { static int said; if (said++ < 8)
        nvlog("G16 pipeline: the vertex shader reads attribute %u and the vertex descriptor does not describe it — it reads undefined values", l); }
    return 0;
}
static uint32_t nvmtl_rt_shape(const nvk_pipeline *p, uint32_t cf[NVMTL_NCOL], uint32_t *rmask)
{
    memset(cf, 0, NVMTL_NCOL * sizeof *cf);
    *rmask = p->rmask;
    if (!p->ncol && p->cfmt) { cf[0] = p->cfmt; *rmask = p->samples > 1 ? 1u : 0u; return 1; }
    uint32_t n = p->ncol > NVMTL_NCOL ? NVMTL_NCOL : p->ncol;
    for (uint32_t i = 0; i < n; i++) cf[i] = p->cfmts[i];
    return n;
}
/* NVMTL_RP_LIGHT=1 (WindowServer only): a render pass keeps only its entry dependency (everything before it, flushed and
   waited for) and drops its exit one. The next pass's entry, and the barriers blits and compute put before themselves,
   already order what follows, so every pass paid two full GPU drains with cache flushes where one does. */
static int nvmtl_rp_light(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_RP_LIGHT");
        on = e && e[0] == '1' && getprogname() && !strcmp(getprogname(), "WindowServer");
        if (on) nvlog("render passes: entry dependency only (NVMTL_RP_LIGHT=1)");
    }
    return on;
}

static VkResult nvmtl_make_render_pass(const nvk_pipeline *p, uint32_t load, VkRenderPass *out)
{
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription atts[2 * NVMTL_NCOL + 1]; uint32_t n = 0;
    VkAttachmentReference cref[NVMTL_NCOL], rref[NVMTL_NCOL], dref = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            ld ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(rmask & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    // framebuffer fetch: the colour attachments are input attachments of the same subpass, in GENERAL layout (the feedback
    // loop Vulkan allows), and every pass declares them so every pipeline of the pass stays compatible
    VkAttachmentReference iref[NVMTL_NCOL];
    const int fetch = nvmtl_fbfetch_on() && ncol;
    for (uint32_t i = 0; fetch && i < ncol; i++) {
        if (cref[i].attachment != VK_ATTACHMENT_UNUSED) cref[i].layout = VK_IMAGE_LAYOUT_GENERAL;
        iref[i] = (VkAttachmentReference){ cref[i].attachment, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkSubpassDescription sp = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS, fetch ? ncol : 0, fetch ? iref : NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL,
        p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency deps[3] = {
        { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0 },
        { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0 },
        { 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT } };
    const VkSubpassDependency light[2] = { deps[0], deps[2] };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, n, atts, 1, &sp, fetch ? 3u : 2u, deps };
    if (nvmtl_rp_light()) { rpci.dependencyCount = fetch ? 2u : 1u; rpci.pDependencies = light; }
    return pvkCreateRenderPass(g_dev, &rpci, NULL, out);
}
int nvmtl_vk_pipeline_create_blend(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin(vs, vn, fs, fn, vkfmt, depthfmt, blend, NULL, out); }
int nvmtl_vk_pipeline_create_vin(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend,
                                 const nvk_vertex_input *vin, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin_ms(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, 1, out); }
_Static_assert(sizeof(((nvk_pipeline *)0)->tess_vb) / sizeof(uint32_t) == NVMTL_TESS_NVB, "nvk_pipeline.tess_vb holds NVMTL_TESS_NVB slots");
_Static_assert(NVMTL_LOAD_ALL == (1u << (NVMTL_NCOL + 2)) - 1u, "NVMTL_LOAD_ALL must be every load bit: NVMTL_NCOL colour + depth + stencil");
_Static_assert(NVMTL_RPX_MAX == (1u << (NVMTL_NCOL + 2)) - 4u, "NVMTL_RPX_MAX must be every nonzero load key minus the 3 that rpv[] holds");

static void nvmtl_pipeline_native_free(nvk_pipeline *p)
{
    if (!p) return;
    free(p->native_spv);
    p->native_spv = NULL;
    p->native_spv_len = 0;
    free(p->native_air_ll);
    p->native_air_ll = NULL;
    free(p->native_air_fc_specs);
    p->native_air_fc_specs = NULL;
    p->native_air_fc_count = 0;
    for (uint32_t i = 0; i < p->n_native_air_var && i < NVMTL_NATIVE_MAX_AIR_VAR; i++) {
        if (p->native_air_var[i].compiled) {
            nvmtl_air_nir_compiled_free((nvmtl_air_nir_compiled *)p->native_air_var[i].compiled);
            free(p->native_air_var[i].compiled);
        }
        memset(&p->native_air_var[i], 0, sizeof p->native_air_var[i]);
    }
    p->n_native_air_var = 0;
    p->native_air_compiled = NULL;
    memset(p->native_air_tg, 0, sizeof p->native_air_tg);
    p->native_air_attempted = 0;
    for (uint32_t i = 0; i < p->n_native_var && i < NVMTL_NATIVE_MAX_VAR; i++) {
        free(p->native_var[i].isa);
        memset(&p->native_var[i], 0, sizeof p->native_var[i]);
    }
    p->n_native_var = 0;
}

static void nvmtl_failed_pipeline(nvk_pipeline *pipeline)
{
    if (pipeline->pipe) pvkDestroyPipeline(g_dev, (VkPipeline)pipeline->pipe, NULL);
    if (pipeline->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)pipeline->mod, NULL);
    if (pipeline->layout) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)pipeline->layout, NULL);
    if (pipeline->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)pipeline->rp, NULL);
    free(pipeline->ag_src);
    nvmtl_pipeline_native_free(pipeline);
    memset(pipeline, 0, sizeof *pipeline);
}
_Static_assert(sizeof(VkRenderPass) == sizeof(void *) && _Alignof(VkRenderPass) == _Alignof(void *), "VkRenderPass bridge ABI");
#define NVMTL_PIPELINE_STAGE(call, what) do { VkResult stage_result = (call); if (stage_result != VK_SUCCESS) { nvlog("vk: %s -> %d", what, stage_result); goto pipeline_failed; } } while (0)
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_);
int nvmtl_vk_pipeline_create_vin_ms(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                    const void *vin_, uint32_t samples, void *out_)
{ return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, NULL, NULL, out_); }
int nvmtl_vk_pipeline_create_tess(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend,
                                  const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out)
{
    if (!td) { nvlog("tess pipeline REFUSED: no tessellation description"); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, samples, td, NULL, out);
}
int nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples,
                                const nvk_tess_desc *td, void *out)
{
    if (!rt || rt->ncol > NVMTL_NCOL) { nvlog("pipeline REFUSED: %u colour attachments (this driver carries %u)", rt ? rt->ncol : 0u, NVMTL_NCOL); return -1; }
    if (nvmtl_vk_init()) return -1;
    uint32_t f0 = 0; while (f0 < rt->ncol && !rt->cfmt[f0]) f0++;
    for (uint32_t i = f0 + 1; !g_indep && i < rt->ncol; i++)
        if (rt->cfmt[i] && memcmp(&rt->blend[i], &rt->blend[f0], sizeof rt->blend[i])) {
            nvlog("pipeline REFUSED: colour attachments %u and %u blend differently and this device has no independentBlend", f0, i); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, rt->ncol ? rt->cfmt[0] : 0u, rt->dfmt, NULL, vin, samples, td, rt, out);
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_);
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_)
{
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_pipeline_create_impl_lifetime_body(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, td, rt, &pending);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out_, 0, sizeof pending); }
    else *(nvk_pipeline *)out_ = pending;
    return result;
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_)
{
    const nvk_blend_state *blend = (const nvk_blend_state *)blend_; const nvk_vertex_input *vin = (const nvk_vertex_input *)vin_; nvk_pipeline *out = (nvk_pipeline *)out_;
    nvk_rt lrt;
    if (!rt) {
        memset(&lrt, 0, sizeof lrt); lrt.ncol = vkfmt ? 1u : 0u; lrt.cfmt[0] = vkfmt; lrt.dfmt = depthfmt;
        lrt.blend[0] = blend ? *blend : (nvk_blend_state){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                           VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf };
        rt = &lrt;
    }
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8) { nvlog("pipeline: rasterSampleCount %u is not carried (1, 2, 4, 8)", samples); return -1; }
    NSData *vdata = nvmtl_address_shader(vs, vn), *fdata = nvmtl_address_shader(fs, fn);
    if (!vdata || !fdata) return -1;
    vs = vdata.bytes; vn = vdata.length; fs = fdata.bytes; fn = fdata.length;
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    NSData *tvsd = nil, *ttcd = nil;
    if (td) {
        if (!g_tess) { nvlog("tess pipeline REFUSED: this device reports no tessellationShader"); return -1; }
        nvt_tese t0;
        if (nvt_scan_tese((const uint32_t *)vs, vn / 4, &t0) || t0.model != 2) { nvlog("tess pipeline REFUSED: the vertex module is not a TessellationEvaluation module after address lowering"); return -1; }
        uint32_t spacing = td->partition == 2 ? 3 : td->partition == 3 ? 2 : 1;
        const char *flip = getenv("NVMTL_TESS_ORDER_FLIP"); int fl = flip && *flip == '1';
        uint32_t order = ((td->winding == 0) != fl) ? 5 : 4;
        size_t ten = 0, tcn = 0, gvn = 0; uint32_t pidloc = ~0u, nvb = 0; const char *why = NULL; char why2[256] = "";
        uint32_t *te = nvmtl_tess_patch_tese((const uint32_t *)vs, vn / 4, spacing, order, &ten, &pidloc, &why);
        if (!te) { nvlog("tess pipeline REFUSED: %s", why ? why : "?"); return -1; }
        uint32_t *tc = nvmtl_tess_make_tcs(&t0, td, vin, pidloc, out->tess_vb, &nvb, &tcn, why2, sizeof why2);
        uint32_t *gv = tc ? nvmtl_tess_make_vs(&gvn) : NULL;
        if (!tc || !gv) { nvlog("tess pipeline REFUSED: %s", tc ? "out of memory building the tessellation vertex stage" : why2); free(te); free(tc); return -1; }
        vdata = [NSData dataWithBytesNoCopy:te length:ten * 4 freeWhenDone:YES];
        ttcd = [NSData dataWithBytesNoCopy:tc length:tcn * 4 freeWhenDone:YES];
        tvsd = [NSData dataWithBytesNoCopy:gv length:gvn * 4 freeWhenDone:YES];
        vs = vdata.bytes; vn = vdata.length;
        out->tess = 1; out->tess_n = td->n; out->tess_fsz = td->patch_type == 2 ? 12 : 8; out->tess_stepfn = td->stepfn;
        out->tess_cpidx = td->cpidx; out->tess_nvb = nvb;
        nvlog("tess pipeline: %s patch, %u control points, partition %u, winding %u%s, factor step %u, scale %u, cp index %u, max %.0f, "
              "%u vertex buffer(s) pulled, patch_id at Location %d, instance_id Location %d",
              td->patch_type == 2 ? "quad" : "triangle", td->n, td->partition, td->winding, fl ? " (vertex order STRAIGHT by NVMTL_TESS_ORDER_FLIP - the negative control)" : "",
              td->stepfn, td->scale_en, td->cpidx, (double)td->maxf, nvb, (int)pidloc, (int)td->inst_loc);
    }
    VkVertexInputBindingDescription vib[NVMTL_NVIN]; VkVertexInputAttributeDescription via[NVMTL_NVIN]; uint32_t nvib = 0, nvia = 0;
    VkVertexInputBindingDivisorDescriptionKHR vdiv[NVMTL_NVIN]; uint32_t ndiv = 0;
    out->vin_dyn = 0;
    if (!td && nvmtl_vertex_input_build(vin, vs, vn, vib, &nvib, via, &nvia, vdiv, &ndiv, &out->vin_mask, &out->vin_dyn, out->vin_stride)) return -1;
    if (out->vin_dyn && !pvkCmdBindVertexBuffers2) { nvlog("apps-dyn pipeline: layout(s) %#x are MTLBufferLayoutStrideDynamic and "
        "vkCmdBindVertexBuffers2 is not loaded — REFUSED", out->vin_dyn); return -1; }
    int hasDepth = rt->dfmt != 0;
    out->has_depth = hasDepth; out->dfmt = rt->dfmt; out->cfmt = rt->ncol ? rt->cfmt[0] : 0u; out->samples = samples;
    out->ncol = rt->ncol; memcpy(out->cfmts, rt->cfmt, sizeof out->cfmts);
    out->has_stencil = rt->dfmt >= VK_FORMAT_S8_UINT && rt->dfmt <= VK_FORMAT_D32_SFLOAT_S8_UINT;
    for (uint32_t i = 0; samples > 1 && i < rt->ncol; i++) if (rt->cfmt[i]) out->rmask |= 1u << i;
    out->stex_hi[0] = nvmtl_spirv_stex_hi(vs, vn); out->stex_hi[1] = nvmtl_spirv_stex_hi(fs, fn);
    nvmtl_spirv_stex_dims_impl(vs, vn, out->stex_dim[0]); nvmtl_spirv_stex_dims_impl(fs, fn, out->stex_dim[1]);
    nvmtl_spirv_texel_mask(vs, vn, out->tbm[0]); nvmtl_spirv_texel_mask(fs, fn, out->tbm[1]);
    out->tbany = 0; for (int k = 0; k < 4; k++) out->tbany |= (out->tbm[0][k] | out->tbm[1][k]) != 0;
    (void)vkfmt;
    VkRenderPass pass = VK_NULL_HANDLE;
    VKCK(nvmtl_make_render_pass(out, 0, &pass), "vkCreateRenderPass");
    out->rp = pass;

    if (!nvmtl_spirv_ok(vs, vn, "vertex module") || !nvmtl_spirv_ok(fs, fn, "fragment module")) return -1;
    if (!td) out->gmask_ok = (uint32_t)(nvmtl_spirv_bmask(vs, vn, out->gmask[0]) && nvmtl_spirv_bmask(fs, fn, out->gmask[1]));
    if (!td) out->gmask2_ok = (uint32_t)(nvmtl_spirv_bmask_x(vs, vn, out->gmask2[0], 1) && nvmtl_spirv_bmask_x(fs, fn, out->gmask2[1], 1));
    VkShaderModuleCreateInfo vsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, vn, (const uint32_t *)vs };
    uint32_t *fcopy = (uint32_t *)malloc(fn);
    if (!fcopy) { nvlog("vk: out of memory copying the fragment module"); return -1; }
    memcpy(fcopy, fs, fn);
    if (ensure_descriptors()) { free(fcopy); return -1; }
    if (!g_heapSet && (nvmtl_spirv_uses_set(vs, vn / 4, 2) || nvmtl_spirv_uses_set(fs, fn / 4, 2))) {
        free(fcopy); nvlog("vk: render pipeline REFUSED - a shader indexes the bindless heap (set 2) and this device has none"); return -1; }
    nvmtl_spirv_retarget_set(fcopy, fn / 4, 1);
    VkShaderModuleCreateInfo fsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fn, fcopy };
    VkShaderModule vmod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE, tvm = VK_NULL_HANDLE, tcm = VK_NULL_HANDLE;
    NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &vsm, NULL, &vmod), "vkCreateShaderModule(vertex)");
    NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &fsm, NULL, &fmod), "vkCreateShaderModule(fragment)");
    VkPipelineShaderStageCreateInfo stages[4] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, td ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : VK_SHADER_STAGE_VERTEX_BIT, vmod, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fmod, "main", NULL } };
    uint32_t nstages = 2;
    if (td) {
        VkShaderModuleCreateInfo tvi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, tvsd.length, (const uint32_t *)tvsd.bytes };
        VkShaderModuleCreateInfo tci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ttcd.length, (const uint32_t *)ttcd.bytes };
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tvi, NULL, &tvm), "vkCreateShaderModule(tessellation vertex)");
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tci, NULL, &tcm), "vkCreateShaderModule(tessellation control)");
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, tvm, "main", NULL };
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, tcm, "main", NULL };
    }

    if (ensure_descriptors()) goto pipeline_failed;
    VkDescriptorSetLayout sl2[4] = { g_setLayout, g_setLayout, g_heapLayout, VK_NULL_HANDLE };
    uint32_t nsl = g_heapSet ? 3 : 2;
    out->fetch_mask = nvmtl_fbfetch_on() ? nvmtl_spirv_fetch_mask(fs, fn) : 0;
    out->fetch_zero = nvmtl_fbfetch_on() ? 0 : nvmtl_spirv_fetch_mask(fs, fn);
    if (out->fetch_mask || out->fetch_zero) {
        pthread_mutex_lock(&g_desc_lock); const int fl = nvmtl_fetch_layouts_locked(); pthread_mutex_unlock(&g_desc_lock);
        if (fl) { nvlog("vk: framebuffer fetch layouts could not be made - pipeline refused"); return -1; }
        if (!g_heapSet) sl2[2] = g_emptyLayout;
        sl2[3] = g_fetchLayout; nsl = 4;
    }
    VkPushConstantRange pc[2]; uint32_t npc = 0;
    if (td) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, NVMTL_TESS_PC_BYTES };
    out->stencil_emu = nvmtl_spirv_stencil_emu(fs, fn);
    // NVMTL_SKIP_FS=<hex>[,<hex>...]: draws with a fragment shader of that FNV-1a hash (the trace's "fs %08x") are skipped,
    // to find which shader hangs the GPU. A diagnostic only; unset, nothing is skipped.
    { const char *sk = getenv("NVMTL_SKIP_FS"); out->skip_draws = 0;
      if (sk && *sk) { uint32_t hh = 2166136261u; const uint8_t *bb = (const uint8_t *)fs; for (size_t i = 0; i < fn; i++) { hh ^= bb[i]; hh *= 16777619u; }
          char want[16]; snprintf(want, sizeof want, "%08x", hh); if (strstr(sk, want)) { out->skip_draws = 1; nvlog("NVMTL_SKIP_FS: fragment shader %s - its draws are skipped", want); } } }
    if (g_sample_locations) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
        out->stencil_emu ? NVMTL_STENCIL_EMU_OFFSET + 4u - NVMTL_SAMPLE_POSITION_OFFSET : NVMTL_SAMPLE_POSITION_BYTES };
    else if (out->stencil_emu) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4u };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, nsl, sl2, npc, npc ? pc : NULL };
    NVMTL_PIPELINE_STAGE(nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &out->layout), "vkCreatePipelineLayout");

    VkPipelineVertexInputDivisorStateCreateInfoKHR vdi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR, NULL, ndiv, vdiv };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, ndiv ? &vdi : NULL, 0, nvib, vib, nvia, via };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
        td ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
    VkPipelineTessellationStateCreateInfo tss = { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 1 };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL };
    // At most 23 states with stencil, dynamic vertex stride, line width, sample locations and dynamic-state3.
    VkDynamicState dyn[24] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
    uint32_t ndyn = hasDepth ? (out->has_stencil ? 16u : 12u) : 9u;
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE; // core Vulkan 1.3, like primitive-restart enable
    if (g_dyn3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (g_provoking) dyn[ndyn++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;
        if (g_clip) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;
    }
    if (out->vin_dyn) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
    if (g_wide) dyn[ndyn++] = VK_DYNAMIC_STATE_LINE_WIDTH;
    if (g_sample_locations && samples > 1) dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;
    VkPipelineDynamicStateCreateInfo dsci = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, ndyn, dyn };
    // Metal has no depth-bias enable switch. Enable it dynamically for nonzero bias, keeping the ordinary zero-bias
    // path disabled rather than making every pipeline use depth bias, and reset it for every new Metal encoder.
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, rt->discard ? VK_TRUE : VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f };
    if (rt->a2one && !g_a2one) { nvlog("pipeline REFUSED: alphaToOneEnabled and this device has no alphaToOne feature"); goto pipeline_failed; }
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
        (VkSampleCountFlagBits)(samples > 1 ? samples : 1), VK_FALSE, 0, NULL,
        rt->a2c ? VK_TRUE : VK_FALSE, rt->a2one ? VK_TRUE : VK_FALSE };
    nvmtl_sample_pattern default_sample;
    VkSampleLocationEXT default_vk[8];
    VkPipelineSampleLocationsStateCreateInfoEXT sample_state = { VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT };
    if (g_sample_locations && samples > 1) {
        if (nvmtl_sample_default(samples > 1 ? samples : 1, &default_sample)) goto pipeline_failed;
        sample_state.sampleLocationsEnable = VK_TRUE;
        sample_state.sampleLocationsInfo = nvmtl_sample_info(&default_sample, default_vk);
        ms.pNext = &sample_state;
    }
    VkPipelineColorBlendAttachmentState cba[NVMTL_NCOL];
    for (uint32_t i = 0; i < rt->ncol; i++) {
        const nvk_blend_state *b = &rt->blend[i];
        cba[i] = rt->cfmt[i]
            ? (VkPipelineColorBlendAttachmentState){ b->enabled, b->src_rgb, b->dst_rgb, b->op_rgb, b->src_alpha, b->dst_alpha, b->op_alpha, b->write_mask }
            : (VkPipelineColorBlendAttachmentState){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0 };
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, VK_LOGIC_OP_COPY, rt->ncol, rt->ncol ? cba : NULL, { 0, 0, 0, 0 } };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0,
        VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS, VK_FALSE, VK_FALSE, { 0 }, { 0 }, 0.0f, 1.0f };
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, nstages, stages,
        &vi, &ia, td ? &tss : NULL, &vps, &rs, &ms, hasDepth ? &ds : NULL, &cb, &dsci, out->layout, out->rp, 0, VK_NULL_HANDLE, -1 };
    NVMTL_PIPELINE_STAGE(nvmtl_opaque_CreateGraphicsPipelines(g_dev, g_vk_pipe_cache, 1, &gp, NULL, &out->pipe), "vkCreateGraphicsPipelines");
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    pvkDestroyShaderModule(g_dev, fmod, NULL);
    pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return 0;
pipeline_failed:
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    if (fmod) pvkDestroyShaderModule(g_dev, fmod, NULL);
    if (vmod) pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return -1;
}

int nvmtl_vk_pipeline_create_fmt(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_depth(vs, vn, fs, fn, bgra, 0, out); }

int nvmtl_vk_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_fmt(vs, vn, fs, fn, 0, out); }

int nvmtl_vk_sampler_create(int linear, int repeat, nvk_sampler *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (nvmtl_vk_init()) return -1;
    VkSamplerAddressMode am = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = am;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler handle = VK_NULL_HANDLE;
    VKCK(nvmtl_sampler_acquire(&sci, &handle), "sampler acquire");
    out->s = (void *)handle;
    out->linear = linear; out->repeat = repeat; out->lod_max = VK_LOD_CLAMP_NONE;
    return 0;
}

int nvmtl_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out)
{
    if (!out) return -1;
    nvmtl_sampler_desc d = {0}; if (desc) d = *desc;
    memset(out, 0, sizeof *out);
    if (!desc || nvmtl_vk_init()) return -1;
    const nvmtl_sampler_caps caps = { g_sampler_anisotropy, g_sampler_mirror_clamp, g_lim.maxSamplerAnisotropy };
    VkSamplerCreateInfo sci;
    if (nvmtl_sampler_info(&d, &caps, &sci)) { nvlog("sampler descriptor unsupported or invalid - refused, not substituted"); return -1; }
    VkSampler h = VK_NULL_HANDLE;
    VkResult r = nvmtl_sampler_acquire(&sci, &h);
    if (r != VK_SUCCESS || h == VK_NULL_HANDLE) { nvlog("vkCreateSampler (full state) -> %d", r); return -1; }
    out->s = (void *)h; out->desc = d; out->full_state = 1; out->lod_min = d.lod_min; out->lod_max = d.lod_max;
    out->linear = d.min_filter || d.mag_filter; out->repeat = d.address_s == 2;
    return 0;
}

void nvmtl_vk_sampler_destroy(nvk_sampler *s)
{
    if (!s || !s->s) return;
    VkSampler handle = (VkSampler)s->s;
    s->s = NULL;
    nvmtl_sampler_release(handle);
}

/* Phase 12: 2D-array images (sampler2DArray / image2DArray) are only admitted into the native Set-0
 * classifier on the opt-in AIR compute path (NVMTL_AIR_COMPILER=nir + NVMTL_AIR_COMPILER_TEX=1) under the
 * Wave32 interlock. Every other configuration keeps arrayed images fail-closed (DESCRIPTOR_BUFFERS -> RADV). */
static int nvmtl_vk_native_air_2darray_allowed(void)
{
    return nvmtl_air_nir_enabled() &&
           (nvmtl_air_nir_textures_enabled() || nvmtl_air_nir_tex3d_enabled()) &&
           nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE")) == 32;
}

/* Item 197 / P10-1: 2D-array images are admitted under either AIR+TEX+Wave32 or P3 opt-in (Wave32). */
static int nvmtl_vk_native_2darray_allowed(void)
{
    return nvmtl_vk_native_air_2darray_allowed() || nvmtl_vk_native_p3_optin_process();
}

static int nvmtl_native_spv_unsupported_extensions(const void *spv, size_t bytes)
{
    /* A conservative scan for OpExtension (10). The native Set-0 contract is plain SPIR-V (none of the
     * metal2vulkan modules declare any extension); an extension module is left on radv rather than assumed. */
    if (!spv || bytes < 20u || (bytes & 3u)) return 1;
    const uint32_t *w = (const uint32_t *)spv;
    if (w[0] != 0x07230203u) return 1;
    const size_t nw = bytes / 4u;
    for (size_t i = 5; i < nw; ) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) return 1;
        if (op == 10u) return 1;    /* OpExtension */
        if (op == 54u) break;       /* OpFunction: end of the declarative section */
        i += wc;
    }
    return 0;
}

static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
int nvmtl_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out) { return nvmtl_vk_compute_pipeline_create_g(cs, n, 0, out); }
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_compute_pipeline_create_g_lifetime_body(cs, n, flags, &pending);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out, 0, sizeof pending); }
    else *(nvk_pipeline *)out = pending;
    return result;
}
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    const void *const ag_src = cs; const size_t ag_srcn = n; uint32_t ag[4];
    NSData *data = nvmtl_address_shader_g_persist(cs, n, flags, ag); if (!data) return -1;
    if (!(flags & 1) && ag[2]) {
        const unsigned long long k = atomic_fetch_add(&g_ag_untraceable, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu compute module(s) built SAFE - a promised access could not be traced to a binding", k);
        data = nvmtl_address_shader_g_persist(cs, n, 1, NULL); if (!data) return -1;
        ag[0] = 0;
    }
    cs = data.bytes; n = data.length;
    if (nvmtl_vk_init()) return -1;
    if (ensure_descriptors()) return -1;
    if (!g_heapSet && nvmtl_spirv_uses_set(cs, n / 4, 2)) {
        nvlog("vk: compute pipeline REFUSED - the kernel indexes the bindless heap (set 2) and this device has none"); return -1; }
    memset(out, 0, sizeof *out);
    if (!(flags & 1) && ag[0]) {
        if (!(out->ag_src = malloc(ag_srcn))) { nvlog("align guard: out of memory keeping a module's source - pipeline REFUSED"); return -1; }
        memcpy(out->ag_src, ag_src, ag_srcn); out->ag_srcn = ag_srcn; out->ag_mask = ag[0]; out->ag_req = ag[1] >= 8 ? ag[1] : 8;
        atomic_fetch_add(&g_ag_guarded, 1);
    }
    if (!nvmtl_spirv_ok(cs, n, "compute module")) return -1;
    out->stex_hi[0] = nvmtl_spirv_stex_hi(cs, n);
    nvmtl_spirv_stex_dims_impl(cs, n, out->stex_dim[0]);
    memset(out->stex_dim[1], (int)NVMTL_STEX_DIM_2D, sizeof out->stex_dim[1]);
    nvmtl_spirv_texel_mask(cs, n, out->tbm[0]); memset(out->tbm[1], 0, sizeof out->tbm[1]);
    out->tbany = (out->tbm[0][0] | out->tbm[0][1] | out->tbm[0][2] | out->tbm[0][3]) != 0;
    out->lin = nvmtl_spirv_has_specid(cs, n / 4, 3);
    out->bmask_ok = (uint32_t)nvmtl_spirv_bmask(cs, n, out->bmask);
    out->bmask2_ok = (uint32_t)nvmtl_spirv_bmask_x(cs, n, out->bmask2, 1);
    /* Stage 2B: classify the compute argument ABI from the module itself, once, here. This is the ONLY place the
     * native path learns what a kernel takes, and it never changes the VkPipeline: the pipeline is built below
     * exactly as before, so a radv fallback is instant. See nvmtl_native_abi.h for the two shapes and why only the
     * push-constant BDA shape is native-encodable. */
    const int native_optin = nvmtl_vk_native_optin_process();
    {
        nvmtl_native_shader_facts nf;
        if (nvmtl_native_facts_from_spirv_ex(cs, n, nvmtl_vk_native_2darray_allowed(), &nf)) {
            const nvmtl_native_abi_kind native_kind = nvmtl_native_abi_classify(&nf);
            const int push_constant_bda = native_kind == NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA &&
                                          nvmtl_native_abi_user_data_words(&nf) > 0;
            out->native_bda_user_data = push_constant_bda ? nvmtl_native_abi_user_data_words(&nf) : 0;
            out->native_textures = nf.set0_images + nf.set0_samplers;
            /* A descriptor-set buffer is a binding the native path cannot encode. Count it as a non-buffer binding
             * so the gate refuses it: otherwise a metal2vulkan kernel with only storage buffers would look like a
             * kernel with no bindings at all and slip into the native path, which is the exact shape (B) mistake
             * nvmtl_native_abi.h exists to prevent. */
            out->native_other_bindings = nf.set0_storage_buffers + nf.set0_uniform_buffers + nf.set2_bindings +
                                         nf.other_sets + (nf.uses_address_table ? 1u : 0u);
            if (!push_constant_bda) out->native_other_bindings++;
        }
    }
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, n, (const uint32_t *)cs };
    VkShaderModule mod = VK_NULL_HANDLE;
    VKCK(pvkCreateShaderModule(g_dev, &smi, NULL, &mod), "vkCreateShaderModule(compute)");
    out->mod = mod;
    VkDescriptorSetLayout sl2c[3] = { g_setLayout, g_setLayout, g_heapLayout };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, g_heapSet ? 3 : 2, sl2c, 1, &pcr };
    VKCK(nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &out->layout), "vkCreatePipelineLayout(compute)");
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL },
        out->layout, VK_NULL_HANDLE, -1 };
    {
        const VkResult pr = nvmtl_opaque_CreateComputePipelines(g_dev, g_vk_pipe_cache, 1, &cpi, NULL, &out->pipe);
        if (pr != VK_SUCCESS) {
            nvlog("vk: vkCreateComputePipelines -> %d", (int)pr);
            return -1;
        }
    }
    out->mod = mod;
    /* Stage 2D: opt-in Set-0 native compute classification. Disabled unless NVMTL_COMPUTE_BACKEND=native is set on
     * a process outside the hard exclusion set, so the default path pays no extraction cost and stores nothing.
     * The VkPipeline above is built exactly as before from the lowered module; a refusal here leaves it on radv.
     *
     * The native path needs the UN-LOWERED module: nvmtl_lower_buffer_addresses_ex rewrites every Set-0 storage
     * buffer into a Binding-640 address table for RADV, which the classifier correctly refuses as ADDRESS_TABLE.
     * ag_src is the translator's Set-0 StorageBuffer module, and its workgroup size is a set of Specialization
     * Constants (SpecId 0..2), so the gfx1103 ISA is compiled per (pipeline, tg) at commit, not here. */
    out->native_abi_kind = 0xFFu;
    out->native_refusal = (uint32_t)NVMTL_NATIVE_FALLBACK_DISABLED;
    if (native_optin) {
        nvmtl_native_shader_facts nf;
        const int have_nf = ag_src && ag_srcn &&
            nvmtl_native_facts_from_spirv_ex(ag_src, ag_srcn, nvmtl_vk_native_2darray_allowed(), &nf);
        const nvmtl_native_abi_kind kind = have_nf ? nvmtl_native_abi_classify(&nf) : NVMTL_NATIVE_ABI_NONE;
        nvmtl_native_fallback why = NVMTL_NATIVE_FALLBACK_DISABLED;
        out->native_abi_kind = (uint32_t)kind;
        out->native_set0_bindings = have_nf ? nf.set0_storage_buffers : 0;
        out->native_set0_buf_mask = have_nf ? nf.set0_storage_mask : 0;
        out->native_set0_tex_mask = have_nf ? nf.set0_sampled_mask : 0;
        out->native_set0_stex_mask = have_nf ? nf.set0_storage_tex_mask : 0;
        out->native_set0_tex_array_mask = have_nf ? nf.set0_sampled_array_mask : 0;
        out->native_set0_stex_array_mask = have_nf ? nf.set0_storage_array_mask : 0;
        out->native_set0_samp_mask = have_nf ? nf.set0_sampler_mask : 0;
        out->native_pc_mask = have_nf ? nf.pc_scalar_mask : 0;
        out->native_pc_count = have_nf ? nf.pc_scalar_used : 0;
        out->native_set0_ptr_sgprs = 0;
        out->native_set0_user_sgpr = 0;
        out->native_user_sgpr = 0;
        out->native_lds_bytes = 0;
        if (have_nf && kind == NVMTL_NATIVE_ABI_SET0_STORAGE) {
            const uint32_t nbind = nf.set0_storage_buffers;
            const uint32_t want_mask = nbind >= 32u ? 0xFFFFFFFFu : ((1u << nbind) - 1u);
            const int spv_ext_ok = !out->lin || !nvmtl_native_spv_unsupported_extensions(ag_src, ag_srcn);
            if (nbind == 0 || nbind > NVMTL_ABI_NBUF) why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
            else if (nf.set0_storage_mask != want_mask) why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
            else if (!spv_ext_ok) why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
            else if (!(out->native_spv = malloc(ag_srcn))) why = NVMTL_NATIVE_FALLBACK_NOT_INITIALISED;
            else {
                memcpy(out->native_spv, ag_src, ag_srcn);
                out->native_spv_len = ag_srcn;
                why = NVMTL_NATIVE_OK;
            }
        } else if (have_nf && kind == NVMTL_NATIVE_ABI_SET0_MIXED) {
            /* P2: Set-0 mixed storage buffers + plain 2D sampled/storage textures + samplers. */
            const uint32_t total_entries = nf.set0_storage_buffers + nf.set0_sampled_textures +
                                           nf.set0_storage_textures + nf.set0_samplers;
            const int spv_ext_ok = !out->lin || !nvmtl_native_spv_unsupported_extensions(ag_src, ag_srcn);
            if (total_entries == 0u || total_entries > NVMTL_SET0_MIXED_MAX_ENTRIES)
                why = NVMTL_NATIVE_FALLBACK_TEXTURE;
            else if (!spv_ext_ok)
                why = NVMTL_NATIVE_FALLBACK_TEXTURE;
            else if (!(out->native_spv = malloc(ag_srcn)))
                why = NVMTL_NATIVE_FALLBACK_NOT_INITIALISED;
            else {
                memcpy(out->native_spv, ag_src, ag_srcn);
                out->native_spv_len = ag_srcn;
                why = NVMTL_NATIVE_OK;
            }
        } else if (have_nf && (nf.set0_images || nf.set0_samplers || nf.set0_unsupported_tex)) {
            why = NVMTL_NATIVE_FALLBACK_TEXTURE;
        } else if (have_nf && kind != NVMTL_NATIVE_ABI_NONE) {
            why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        } else {
            why = NVMTL_NATIVE_FALLBACK_DISABLED;
        }
        out->native_refusal = (uint32_t)why;
        if (why == NVMTL_NATIVE_OK) {
            out->native_eligible = 1;
            out->native_bda_user_data = 0;
            out->native_textures = (kind == NVMTL_NATIVE_ABI_SET0_MIXED)
                ? (nf.set0_sampled_textures + nf.set0_storage_textures + nf.set0_samplers) : 0u;
            out->native_other_bindings = 0;
        } else {
            out->native_eligible = 0;
            if (out->native_spv) { free(out->native_spv); out->native_spv = NULL; out->native_spv_len = 0; }
            if (kind == NVMTL_NATIVE_ABI_SET0_STORAGE) {
                out->native_bda_user_data = 0;
                out->native_textures = 0;
                out->native_other_bindings = nf.set0_storage_buffers ? nf.set0_storage_buffers : 1u;
            }
        }
    }
    return 0;
}

int nvmtl_vk_tg_reject(const uint32_t l[3], const uint32_t *t, const char *kernel, uint32_t lin)
{
    static _Atomic unsigned zero_n, over_n, lin_n;
    if (!l[0] || !l[1] || !l[2] || (t && (!t[0] || !t[1] || !t[2]))) {
        if (!zero_n++) nvlog("dispatch: zero dimension (%s grid %ux%ux%u tg %ux%ux%u) is a silent no-op, as on Apple - first of its kind in this process",
            kernel ? kernel : "-", t ? t[0] : 0, t ? t[1] : 0, t ? t[2] : 0, l[0], l[1], l[2]);
        return 1;
    }
    if (g_state != 1) return 0;
    const uint32_t *w = g_lim.maxComputeWorkGroupSize;
    if (lin && (l[0] > w[0] || l[1] > w[1] || l[2] > w[2]) && (uint64_t)l[0] * l[1] * l[2] <= g_lim.maxComputeWorkGroupInvocations) {
        if (!lin_n++) nvlog("dispatch: %s threadgroup %ux%ux%u runs LINEARIZED as %ux1x1 (SpecId 3) - over the per-dimension limit %ux%ux%u, inside %u invocations",
            kernel ? kernel : "-", l[0], l[1], l[2], l[0] * l[1] * l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations);
        return 0;
    }
    if (l[0] > w[0] || l[1] > w[1] || l[2] > w[2] || (uint64_t)l[0] * l[1] * l[2] > g_lim.maxComputeWorkGroupInvocations) {
        unsigned n = ++over_n;
        if (n <= 16 || !(n & 1023))
            nvlog("dispatch REFUSED: %s threadgroup %ux%ux%u exceeds the hardware limit %ux%ux%u (%u invocations) - launched, QMD CTA_THREAD_DIMENSION2 (8 bits) wraps and SKEDCHECK16 kills the channel (Xid 13); skipped [%u so far]",
                  kernel ? kernel : "-", l[0], l[1], l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations, n);
        return 1;
    }
    return 0;
}
static pthread_mutex_t g_var_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ag_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_pipeline *nvmtl_align_guard_pick(nvk_cmdbuf *c, nvk_pipeline *p)
{
    if (!p->ag_mask) return p;
    const nvmtl_bindtable *t = (const nvmtl_bindtable *)c->table;
    const uint64_t m = (uint64_t)p->ag_req - 1;
    int bad = -1; uint64_t at = 0;
    for (uint32_t b = 0; b < 32 && b < NVMTL_NBUF; b++) {
        if (!(p->ag_mask & (1u << b))) continue;
        const nvmtl_slot *s = t ? &t->s[0][b] : NULL;
        if (s && s->kind == NVMTL_SLOT_BUF && ((s->address + s->off) & m)) { bad = (int)b; at = s->address + s->off; break; }
    }
    if (bad < 0) return p;
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *sp = (nvk_pipeline *)p->ag_safe;
    if (!sp && p->ag_src) {
        sp = calloc(1, sizeof *sp);
        if (sp && nvmtl_vk_compute_pipeline_create_g(p->ag_src, p->ag_srcn, 1, sp)) { free(sp); sp = NULL; }
        p->ag_safe = sp;
        nvlog("align guard: buffer %d bound at GPU address %#llx is not %u-aligned - %s", bad, (unsigned long long)at, p->ag_req,
              sp ? "this kernel now runs its SAFE module on such bindings (Apple runs a broken alignment promise exactly)" : "SAFE module FAILED - such dispatches are SKIPPED");
    }
    pthread_mutex_unlock(&g_ag_lock);
    const unsigned long long k = atomic_fetch_add(&g_ag_switched, 1) + 1;
    if (!(k & (k - 1))) nvlog("align guard: %llu dispatch(es) ran a SAFE module (%llu modules guarded)", k, (unsigned long long)atomic_load(&g_ag_guarded));
    return sp;
}
static VkPipeline nvmtl_compute_variant(nvk_pipeline *p, const uint32_t l[3])
{
    if (nvmtl_vk_tg_reject(l, NULL, "(variant)", p->lin)) return VK_NULL_HANDLE;
    if (!p->mod) return (VkPipeline)p->pipe;
    VkPipeline found = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_var_lock);
    for (uint32_t i = 0; i < p->nvar; i++) if (!memcmp(p->var[i].l, l, sizeof p->var[i].l)) { found = (VkPipeline)p->var[i].pipe; break; }
    if (!found) {
        const uint32_t *wl = g_lim.maxComputeWorkGroupSize;
        uint32_t sd[4] = { l[0], l[1], l[2], (p->lin && (l[0] > wl[0] || l[1] > wl[1] || l[2] > wl[2])) ? 1u : 0u };
        VkSpecializationMapEntry me[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } };
        VkSpecializationInfo si = { 4, me, 16, sd };
        /* Wave size pin (NVMTL_COMPUTE_WAVE_SIZE, nvmtl_wave_size.h): sent only where it is valid for this local
           size. If the driver refuses a pinned pipeline the variant is built again unpinned, so a pin can never
           turn into a skipped dispatch. The persistent VkPipelineCache is threaded through both attempts, and a
           successful compile is counted for the debounced flush. */
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, 0 };
        uint32_t wsize = 0; int wfull = 0;
        if (nvmtl_wave_pin(&g_wave, l, sd[3], &wsize, &wfull)) rss.requiredSubgroupSize = wsize;
        VkResult r = VK_ERROR_UNKNOWN;
        for (int pinned = wsize ? 1 : 0; ; pinned = 0) {
            VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, pinned ? &rss : NULL,
                  pinned && wfull ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0,
                  VK_SHADER_STAGE_COMPUTE_BIT, (VkShaderModule)p->mod, "main", &si },
                (VkPipelineLayout)p->layout, VK_NULL_HANDLE, -1 };
            found = VK_NULL_HANDLE;
            r = pvkCreateComputePipelines(g_dev, g_vk_pipe_cache, 1, &cpi, NULL, &found);
            if (r == VK_SUCCESS) { nvmtl_pipe_cache_note_pipeline(); break; }
            if (found) pvkDestroyPipeline(g_dev, found, NULL);
            found = VK_NULL_HANDLE;
            if (!pinned) break;
            static _Atomic unsigned wave_fb;
            const unsigned long long k = atomic_fetch_add(&wave_fb, 1) + 1;
            if (!(k & (k - 1))) nvlog("vk: compute variant %ux%ux%u: the driver refused a required subgroup size of %u%s (result %d) - built UNPINNED instead, %llu refusal(s) so far",
                l[0], l[1], l[2], wsize, wfull ? " with full subgroups" : "", r, k);
        }
        if (r != VK_SUCCESS) {
            if (found) pvkDestroyPipeline(g_dev, found, NULL);
            nvlog("vk: compute variant %ux%ux%u -> %d — this dispatch is SKIPPED", l[0], l[1], l[2], r); found = VK_NULL_HANDLE;
        }
        else {
            if (p->nvar == p->capvar && p->capvar < NVMTL_NVAR_MAX) {
                uint32_t cap = p->capvar ? p->capvar * 2 : NVMTL_NVAR;
                struct nvmtl_cvar *g = realloc(p->var, cap * sizeof *g);
                if (g) { p->var = g; p->capvar = cap;
                    if (cap > NVMTL_NVAR) nvlog("vk: cvar1 one kernel now has %u threadgroup-size variants (table grown to %u)", p->nvar, cap); }
            }
            if (p->nvar < p->capvar) { memcpy(p->var[p->nvar].l, l, sizeof p->var[p->nvar].l); p->var[p->nvar].pipe = found; p->nvar++; }
            else { static int said; if (!said++) nvlog("vk: one kernel was dispatched with more than %u threadgroup sizes — variants now leak", p->capvar); }
        }
    }
    pthread_mutex_unlock(&g_var_lock);
    return found;
}

int nvmtl_vk_cmd_dispatch_sass(nvk_cmdbuf *c,
                               const void *sass, uint32_t sass_len,
                               uint32_t regs, uint32_t smem, uint32_t barriers, uint32_t nparams,
                               const uint32_t threads[3], const uint32_t tg[3])
{
#if defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE
    (void)c; (void)sass; (void)sass_len; (void)regs; (void)smem; (void)barriers;
    (void)nparams; (void)threads; (void)tg;
    return -3;
#else
    static int (*hook)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                       const uint64_t *, uint32_t, const uint32_t *, const uint32_t *);
    static int looked;
    uint64_t params[16];
    uint32_t grid[3];

    if (!c || !c->cb || !sass || !sass_len) return -1;
    if (nvmtl_vk_vendor() != 0x10de) return -3;     /* NVIDIA machine code: the caller dispatches the SPIR-V instead */
    if (nparams > 16) { nvlog("sass dispatch: %u parameters is more than 16 — REFUSED", nparams); return -2; }

    if (!looked) {

        const char *path = getenv("NVMTL_NVK_DYLIB");
        void *h = dlopen(path && *path ? path : "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib",
                         RTLD_NOW | RTLD_LOCAL);
        looked = 1;
        if (!h) nvlog("sass dispatch: cannot open NVK: %s", dlerror());
        else {
            hook = (int (*)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                            const uint64_t *, uint32_t, const uint32_t *, const uint32_t *))
                       dlsym(h, "nvmtl_nvk_dispatch_sass_v1");
            nvlog("sass dispatch: NVK hook %s", hook ? "found" : "MISSING — this NVK predates it");
        }
    }
    if (!hook) return -3;

    for (int d = 0; d < 3; d++) {
        if (!tg[d] || !threads[d]) return -4;
        if (threads[d] % tg[d]) {
            nvlog("sass dispatch: %u threads is not a whole number of %u-wide groups on axis %d — "
                  "REFUSED, the SPIR-V path owns the partial tail", threads[d], tg[d], d);
            return -5;
        }
        grid[d] = threads[d] / tg[d];
    }

    if (!c->table) { nvlog("sass dispatch: no bind table"); return -6; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < nparams; i++) {
        nvmtl_slot *s = &t->s[0][i];
        if (s->kind != NVMTL_SLOT_BUF || !s->address) {
            nvlog("sass dispatch: parameter %u wants a buffer at [[buffer(%u)]] and slot kind is %u "
                  "— REFUSED", i, i, s->kind);
            return -7;
        }
        params[i] = s->address + (uint64_t)s->off;
    }

    int rc = hook(c->cb, sass, sass_len, regs, smem, barriers, params, nparams, tg, grid);
    if (rc) { nvlog("sass dispatch: NVK refused it, rc=%d", rc); return -8; }
    if (nvmtl_trace_on())
        nvtrace("SASS DISPATCH %u B, regs %u, %u param(s) | tg %ux%ux%u grid %ux%ux%u | p0 0x%llx",
                sass_len, regs, nparams, tg[0], tg[1], tg[2], grid[0], grid[1], grid[2],
                nparams ? (unsigned long long)params[0] : 0ull);
    return 0;
#endif
}

void nvmtl_vk_cmd_dispatch_threads(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t threads[3], const uint32_t tgIn[3])
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_cb_diag_pipe(c, p, 2u, 1u);
    c->diag_draw_count++;
    uint32_t tg[3], groups[3];
    for (int d = 0; d < 3; d++) { if (!tgIn[d] || !threads[d]) return; tg[d] = tgIn[d]; groups[d] = (threads[d] + tg[d] - 1) / tg[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    int bound = 0;
    for (uint32_t mask = 0; mask < 8; mask++) {
        uint32_t local[3], gc[3], tbase[3] = { 0, 0, 0 }, gbase[3] = { 0, 0, 0 }; int nonempty = 1;
        for (int d = 0; d < 3; d++) {
            uint32_t full = threads[d] / tg[d], tail = threads[d] % tg[d];
            local[d] = tg[d]; gc[d] = 0;
            if (!(mask & (1u << d))) gc[d] = full;
            else if (!tail) nonempty = 0;
            else { local[d] = tail; gc[d] = 1; tbase[d] = full * tg[d]; gbase[d] = full; }
            if (!gc[d]) nonempty = 0;
        }
        if (!nonempty) continue;
        VkPipeline vp = nvmtl_compute_variant(p, local);
        if (!vp) { c->skipped++; continue; }
        pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, vp);
        if (!bound) { pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->dyn_out); bound = 1; }
        // Metal allows any group count per axis; Vulkan caps it (NVK: 0x7fffffff x 65535 x 65535, the width of the QMD
        // grid fields). Geekbench's OpenCL Face Detection dispatched past 65535 on y and NAK's nak_fill_qmd aborted the
        // process. Split into chunks and advance thread_base/threadgroup_base, which the translated kernel adds to
        // GlobalInvocationId/WorkgroupId, so every chunk sees the positions of the whole grid.
        uint32_t cap[3];
        for (int d = 0; d < 3; d++) cap[d] = g_lim.maxComputeWorkGroupCount[d] ? g_lim.maxComputeWorkGroupCount[d] : 65535;
        if ((gc[0] > cap[0] || gc[1] > cap[1] || gc[2] > cap[2])) {
            static int said;
            if (!said++) nvlog("vk: dispatch of %ux%ux%u groups exceeds the device's %ux%ux%u — split into chunks",
                               gc[0], gc[1], gc[2], cap[0], cap[1], cap[2]);
        }
        for (uint32_t z = 0; z < gc[2]; z += cap[2])
        for (uint32_t y = 0; y < gc[1]; y += cap[1])
        for (uint32_t x = 0; x < gc[0]; x += cap[0]) {
            uint32_t off[3] = { x, y, z }, n[3];
            for (int d = 0; d < 3; d++) n[d] = gc[d] - off[d] < cap[d] ? gc[d] - off[d] : cap[d];
            uint32_t pc[12] = { threads[0], threads[1], threads[2],
                                tbase[0] + off[0] * local[0], tbase[1] + off[1] * local[1], tbase[2] + off[2] * local[2],
                                gbase[0] + off[0], gbase[1] + off[1], gbase[2] + off[2], groups[0], groups[1], groups[2] };
            pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
            pvkCmdDispatch(c->cb, n[0], n[1], n[2]);
        }
    }
}
void nvmtl_vk_cmd_dispatch_indirect_tg(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off, const uint32_t tgIn[3])
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_cb_diag_pipe(c, p, 2u, 1u);
    c->diag_draw_count++;
    uint32_t tg[3], g[3] = { 0, 0, 0 };
    for (int d = 0; d < 3; d++) { if (!tgIn[d]) return; tg[d] = tgIn[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return; }
    VkPipeline vp = nvmtl_compute_variant(p, tg);
    if (!vp) { c->skipped++; return; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    (void)g;   // the grid is the GPU's to write: never read at record time (it was stale or 0, Eevee's light culling)
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, vp);
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->dyn_out);
    // 0x80000000 | threadgroup size: the shader takes threads_per_grid and threadgroups_per_grid from NumWorkgroups
    // (translator stage_input/kernel_grid.rs), the grid the GPU actually dispatched
    const uint32_t F = 0x80000000u;
    uint32_t pc[12] = { F | tg[0], F | tg[1], F | tg[2], 0, 0, 0, 0, 0, 0, F, F, F };
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
}
/* Stage 2 Phase 1: the opt-in native backend's readiness probe.
 *
 * `NVMTL_COMPUTE_BACKEND=native` is necessary but not sufficient. The native backend can only encode a dispatch when
 * it can read the compiler's ISA and RSRC words out of the pipeline cache, which needs a VkPipelineCache and the
 * driver's vkGetPipelineCacheData. This probe answers whether that machinery exists in this process. It does NOT
 * submit GPU work, allocate a BO or open a device: it reads the cache blob, decodes it with nvmtl_radv_binary, and
 * reports whether a wave32 legacy shader binary was found.
 *
 * In Stage 2 Phase 1 the probe is deliberately NOT wired to a live submit: even when it reports ready, the routing
 * still ends at the existing RADV dispatch below. The native ops table has no live transport in Phase 1 (the only
 * transport is the offline mock), so a "ready" answer means the encoder COULD run, not that it will. Phase 2 wires
 * the submit. This keeps Phase 1 strictly offline while making the capability observable.
 *
 * TIMING. The backend is resolved once, on the first compute dispatch, so the probe sees whatever the pipeline cache
 * held at that moment. A process whose first compute dispatch precedes its first compute pipeline sees an empty cache
 * and reports "not ready"; that is correct for Phase 1 (it changes no behaviour) and Phase 2 must re-probe at the
 * point it actually has a shader to encode, rather than reusing this latched answer.
 *
 * Returns 1 when the process has the machinery for the native path, 0 otherwise. Never fatal. */
static int g_native_ready_probed;
static int g_native_ready;

static int nvmtl_native_backend_probe(void)
{
    if (g_native_ready_probed) return g_native_ready;
    g_native_ready_probed = 1;
    g_native_ready = 0;

    if (!g_vk_pipe_cache || !pvkGetPipelineCacheData) return 0;

    size_t sz = 0;
    if (pvkGetPipelineCacheData(g_dev, g_vk_pipe_cache, &sz, NULL) != VK_SUCCESS || sz == 0) return 0;

    /* The cache can be large; a bounded read is enough to find the shader binary, and refusing an oversized cache is
     * safer than an unbounded allocation in the driver. */
    enum { kMaxCacheBytes = 4u << 20 };
    if (sz > kMaxCacheBytes) return 0;

    uint8_t *blob = (uint8_t *)malloc(sz);
    if (!blob) return 0;
    size_t got = sz;
    const int ok = pvkGetPipelineCacheData(g_dev, g_vk_pipe_cache, &got, blob) == VK_SUCCESS;

    nvmtl_radv_extraction ex;
    nvmtl_radv_status st = ok ? nvmtl_radv_extract(blob, got, &ex) : NVMTL_RADV_ERR_ARG;
    free(blob);

    if (st != NVMTL_RADV_OK) {
        nvlog("native backend: not ready -- %s", nvmtl_radv_status_name(st));
        return 0;
    }

    /* A ready answer means the machinery exists AND the compiler's own words say wave32. */
    g_native_ready = ex.shader.isa_bytes > 0 && ex.abi.vgpr_encoding_matches_wave32;
    nvlog("native backend: probe %s (%u-byte ISA, RSRC1 0x%08X USER_SGPR %u, wave32 %d)",
          g_native_ready ? "ready" : "not ready", ex.shader.isa_bytes, ex.shader.rsrc1, ex.abi.user_sgpr,
          ex.abi.vgpr_encoding_matches_wave32);
    return g_native_ready;
}

/* Stage 0 routing: resolve the backend once per process, then answer for one dispatch.
 *
 * Stage 2 Phase 1 makes `native_ready` a real capability probe (nvmtl_native_backend_probe) instead of the Stage 0
 * constant 0. The ROUTING is unchanged: even when native is selected and ready, nvmtl_vk_cmd_dispatch still ends at
 * the existing RADV dispatch, because Phase 1 has no live native transport. What the probe buys is an observable,
 * honest answer: a process that asks for native sees whether the backend could encode its work, and the per-dispatch
 * gate's counters record what would have happened.
 *
 * Returns NVMTL_BACKEND_RADV or NVMTL_BACKEND_NATIVE. `why` receives the reason when the answer is radv. */
static nvmtl_backend nvmtl_compute_backend_for(const nvmtl_native_dispatch *d, nvmtl_native_fallback *why)
{
    if (!g_compute_backend_resolved) {
        const int native_ready = nvmtl_native_backend_probe();
        g_compute_backend = nvmtl_compute_backend_select(getprogname(), getenv("NVMTL_COMPUTE_BACKEND"),
                                                         native_ready, why);
        g_compute_backend_resolved = 1;
        if (g_compute_backend != NVMTL_BACKEND_RADV || (getenv("NVMTL_COMPUTE_BACKEND") &&
                                                        getenv("NVMTL_COMPUTE_BACKEND")[0]))
            nvlog("compute backend: %s (NVMTL_COMPUTE_BACKEND=%s)%s",
                  g_compute_backend == NVMTL_BACKEND_NATIVE ? "native" : "radv",
                  getenv("NVMTL_COMPUTE_BACKEND") ? getenv("NVMTL_COMPUTE_BACKEND") : "(unset)",
                  (why && *why != NVMTL_NATIVE_OK) ? " -- falling back" : "");
    }

    /* The per-dispatch gate runs every time: a process may be eligible overall and still have one dispatch the
     * native backend cannot encode. */
    nvmtl_native_fallback r = nvmtl_native_compute_can_handle(g_compute_backend, d);
    nvmtl_compute_backend_stats_note(&g_compute_backend_stats, r);
    if (why) *why = r;
    return (r == NVMTL_NATIVE_OK) ? NVMTL_BACKEND_NATIVE : NVMTL_BACKEND_RADV;
}

/* Stage 2 Phase 1: report the routing counters, so a live run can prove which dispatches WOULD have moved and why.
 * A test or a diagnostic calls this; it changes no state. */
void nvmtl_vk_compute_backend_counts(nvmtl_compute_backend_stats *out)
{
    if (out) *out = g_compute_backend_stats;
}

/* P1 telemetry: the same snapshot under the NVMTLNativeComputeStats name, including dispatches_native_indirect. */
void nvmtl_vk_native_compute_stats(NVMTLNativeComputeStats *out)
{
    if (out) *out = g_compute_backend_stats;
}

/* ---- Stage 2D: the opt-in native compute commit path -----------------------------------------------------------------
 *
 * Everything below is inert unless nvmtl_vk_native_optin_process() is 1: NVMTL_COMPUTE_BACKEND=native on a process
 * outside the hard exclusion set. The runtime is opened lazily on the first native commit, never at load and never
 * for WindowServer or a graphics/video process. The record is built by NVMTLObjects.m while it still encodes the
 * RADV command buffer, so a refusal anywhere below leaves the existing path untouched. */

#define NVMTL_DRV_MAX_EVENTS 32
typedef struct {
    void *metal;
    nvmtl_native_event ev;
    uint64_t promised;
    int used;
} nvmtl_drv_event_slot;

static int g_native_optin_process = -1;
static int g_native_p2_optin_process = -1;
static int g_native_blit_optin_process = -1;
static int g_native_render_optin_process = -1;
static int g_native_render_g2_optin_process = -1;
static int g_native_render_g2_private_buf_optin_process = -1;
static int g_native_render_g2_managed_buf_optin_process = -1;
static int g_native_bus_takeover_optin_process = -1;
static NVMTLNativeBlitStats g_native_blit_stats;
static pthread_mutex_t g_native_blit_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_native_drv_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_native_drv_events_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_drv_event_slot g_native_drv_events[NVMTL_DRV_MAX_EVENTS];
static nvmtl_phxn_c *g_native_phxn;
static nvmtl_native_async *g_native_async;
static struct nvmtl_phx_transport *g_native_iosurf_phx_tr;
static nvmtl_iosurface_vmidb_cache *g_native_iosurf_vmidb_cache;
static int g_native_iosurf_init_attempted;

int nvmtl_vk_native_optin_process(void)
{
    if (g_native_optin_process >= 0) return g_native_optin_process;
    const char *kill = getenv("NVMTL_NO_NATIVE_COMPUTE");
    if (kill && kill[0] == '1' && kill[1] == '\0') {
        g_native_optin_process = 0;
        return 0;
    }
    const char *env = getenv("NVMTL_COMPUTE_BACKEND");
    const int optin = nvmtl_compute_backend_parse(env) == NVMTL_BACKEND_NATIVE &&
                      !nvmtl_compute_backend_excluded_process(getprogname());
    g_native_optin_process = optin ? 1 : 0;
    if (optin) nvlog("native compute: opt-in process confirmed (NVMTL_COMPUTE_BACKEND=native)");
    return g_native_optin_process;
}

int nvmtl_vk_native_p2_optin_process(void)
{
    if (g_native_p2_optin_process >= 0) return g_native_p2_optin_process;
    nvmtl_native_p2_reject why = NVMTL_NATIVE_P2_REJECT_NONE;
    const int on = nvmtl_native_p2_enabled_env(getprogname(),
                                               getenv("NVMTL_COMPUTE_BACKEND"),
                                               getenv("NVMTL_COMPUTE_P2"),
                                               getenv("NVMTL_NO_NATIVE_COMPUTE"),
                                               &why);
    g_native_p2_optin_process = on ? 1 : 0;
    if (on) nvlog("native compute P2: opt-in confirmed (NVMTL_COMPUTE_P2=1)");
    return g_native_p2_optin_process;
}

int nvmtl_vk_native_blit_optin_process(void)
{
    if (g_native_blit_optin_process >= 0) return g_native_blit_optin_process;
    nvmtl_blit_fallback_reason why = NVMTL_BLIT_FB_NONE;
    const char *env = getenv("NVMTL_BLIT_BACKEND");
    const int optin = nvmtl_blit_backend_select(getprogname(), env, &why) == NVMTL_BLIT_BACKEND_NATIVE;
    g_native_blit_optin_process = optin ? 1 : 0;
    if (optin) nvlog("native blit: opt-in process confirmed (NVMTL_BLIT_BACKEND=native)");
    return g_native_blit_optin_process;
}

/* Item 166: strict default-OFF render opt-in. Active only when NVMTL_RENDER_BACKEND=native,
 * NVMTL_RENDER_ALLOW_PROC exactly names this process, and NVMTL_NO_NATIVE_RENDER != "1". */
int nvmtl_vk_native_render_optin_process(void)
{
    if (g_native_render_optin_process >= 0) return g_native_render_optin_process;
    const int active = nvmtl_g1_runtime_init_from_env();
    g_native_render_optin_process = active ? 1 : 0;
    if (active) nvlog("native render: opt-in process confirmed (NVMTL_RENDER_BACKEND=native)");
    return g_native_render_optin_process;
}

/* Item 171: strict default-OFF G2 3D opt-in. Requires the full G1 render opt-in contract plus
 * NVMTL_RENDER_G2=1 (or alias NVMTL_RENDER_G2_ENABLE=1). Independent of G1 so G2 can be bisected. */
int nvmtl_vk_native_render_g2_optin_process(void)
{
    if (g_native_render_g2_optin_process >= 0) return g_native_render_g2_optin_process;
    const int active = nvmtl_g2_runtime_init_from_env();
    g_native_render_g2_optin_process = active ? 1 : 0;
    if (active) nvlog("native render G2: opt-in process confirmed (NVMTL_RENDER_G2=1)");
    return g_native_render_g2_optin_process;
}

/* Item 275: strict default-OFF G2 Private buffer mirror gate. Exact "1" only; requires the existing
 * G2 render opt-in. It NEVER consults NVMTL_COMPUTE_P3, the compute backend or the Wave32 compute
 * interlock: the G2 Private path is independent of compute/P3. */
int nvmtl_vk_native_render_g2_private_buf_optin_process(void)
{
    if (g_native_render_g2_private_buf_optin_process >= 0) return g_native_render_g2_private_buf_optin_process;
    const int selected = nvmtl_g2_pmirror_env_selected(getenv(NVMTL_G2_PMIRROR_ENV));
    const int active = (selected && nvmtl_vk_native_render_g2_optin_process()) ? 1 : 0;
    g_native_render_g2_private_buf_optin_process = active;
    if (active) nvlog("native render G2 private buf: opt-in process confirmed (%s=1)", NVMTL_G2_PMIRROR_ENV);
    return g_native_render_g2_private_buf_optin_process;
}

/* Item 287: strict default-OFF G2 Managed buffer snapshot mirror gate. Exact "1" only; requires the
 * existing G2 render opt-in. It never consults NVMTL_RENDER_G2_PRIVATE_BUF, NVMTL_COMPUTE_P3, the
 * compute backend or the Wave32 interlock. */
int nvmtl_vk_native_render_g2_managed_buf_optin_process(void)
{
    if (g_native_render_g2_managed_buf_optin_process >= 0) return g_native_render_g2_managed_buf_optin_process;
    const int selected = nvmtl_g2_mmirror_env_selected(getenv(NVMTL_G2_MMIRROR_ENV));
    const int active = (selected && nvmtl_vk_native_render_g2_optin_process()) ? 1 : 0;
    g_native_render_g2_managed_buf_optin_process = active;
    if (active) nvlog("native render G2 managed buf: opt-in process confirmed (%s=1)", NVMTL_G2_MMIRROR_ENV);
    return g_native_render_g2_managed_buf_optin_process;
}

/* Wave 11 / W11-NM2: strict default-OFF unified-bus TAKEOVER opt-in. Active only when
 * NVMTL_BACKEND=native (or "1") AND NVMTL_NATIVE_BUS_TAKEOVER=1, without requiring
 * NVMTL_COMPUTE_BACKEND=native. Enables persistent VMID-B _nativeBuf allocation for Shared buffers. */
int nvmtl_vk_native_bus_takeover_optin_process(void)
{
    if (g_native_bus_takeover_optin_process >= 0) return g_native_bus_takeover_optin_process;
    if (nvmtl_vk_native_fallback_forced()) {
        g_native_bus_takeover_optin_process = 0;
        return 0;
    }
    const char *be = getenv("NVMTL_BACKEND");
    const char *tk = getenv("NVMTL_NATIVE_BUS_TAKEOVER");
    const int be_native = be && (strcasecmp(be, "native") == 0 || (be[0] == '1' && be[1] == '\0'));
    const int tk_on = tk && tk[0] == '1';
    const int active = (be_native && tk_on) ? 1 : 0;
    g_native_bus_takeover_optin_process = active;
    if (active) nvlog("native bus takeover: opt-in process confirmed (NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1)");
    return g_native_bus_takeover_optin_process;
}

/* ---- Stage 3 Phase 5: strict opt-in AIR -> NIR -> ACO attempt -------------------------------------------------
 *
 * Nothing here runs unless NVMTL_COMPUTE_BACKEND=native AND NVMTL_AIR_COMPILER=nir on a non-excluded process.
 * attach_air is called at compute pipeline creation; it returns immediately (no allocation, no dlopen) for the
 * default path. try_air is called when a recorded dispatch supplies a real threadgroup shape; it attempts the
 * dylib compile and caches the result or the refusal. Every failure is counted by the loader and leaves the
 * existing SPIR-V/RADV path untouched (the pipeline was created from SPIR-V as before and remains eligible for
 * its existing native Set-0 path). */

static nvmtl_native_air_var *nvmtl_vk_native_find_air_var(nvk_pipeline *p, const uint32_t tg[3])
{
    if (!p || !tg) return NULL;
    for (uint32_t i = 0; i < p->n_native_air_var && i < NVMTL_NATIVE_MAX_AIR_VAR; i++) {
        nvmtl_native_air_var *v = &p->native_air_var[i];
        if (v->tg[0] == tg[0] && v->tg[1] == tg[1] && v->tg[2] == tg[2]) return v;
    }
    return NULL;
}

void nvmtl_vk_compute_pipeline_attach_air(nvk_pipeline *p, const char *ll)
{
    if (!p || !ll || !ll[0]) return;
    if (!nvmtl_air_nir_enabled()) return;   /* default path: zero behavior change, never dlopen */
    if (p->native_air_ll && !strcmp(p->native_air_ll, ll) && p->native_air_fc_count == 0u) return;
    char *copy = strdup(ll);
    if (!copy) return;
    free(p->native_air_ll);
    p->native_air_ll = copy;
    free(p->native_air_fc_specs);
    p->native_air_fc_specs = NULL;
    p->native_air_fc_count = 0u;
    for (uint32_t i = 0; i < p->n_native_air_var && i < NVMTL_NATIVE_MAX_AIR_VAR; i++) {
        if (p->native_air_var[i].compiled) {
            nvmtl_air_nir_compiled_free((nvmtl_air_nir_compiled *)p->native_air_var[i].compiled);
            free(p->native_air_var[i].compiled);
        }
        memset(&p->native_air_var[i], 0, sizeof p->native_air_var[i]);
    }
    p->n_native_air_var = 0;
    p->native_air_compiled = NULL;
    memset(p->native_air_tg, 0, sizeof p->native_air_tg);
    p->native_air_attempted = 0;
}

void nvmtl_vk_compute_pipeline_attach_air_fc(nvk_pipeline *p, const char *ll,
                                             const void *fc_specs, uint32_t fc_spec_count)
{
    if (!p || !ll || !ll[0]) return;
    if (!nvmtl_air_nir_enabled()) return;   /* default path: zero behavior change, never dlopen */
    if (fc_spec_count == 0u || !fc_specs || fc_spec_count > NULLARC_AIR_NIR_MAX_FC_SPECS) {
        nvmtl_vk_compute_pipeline_attach_air(p, ll);
        return;
    }
    const size_t fc_bytes = (size_t)fc_spec_count * sizeof(nullarc_air_nir_fc_spec_t);
    const int same_ll = (p->native_air_ll && !strcmp(p->native_air_ll, ll));
    const int same_fc = (p->native_air_fc_count == fc_spec_count) &&
                        (p->native_air_fc_specs && !memcmp(p->native_air_fc_specs, fc_specs, fc_bytes));
    if (same_ll && same_fc) return;
    void *fc_copy = malloc(fc_bytes);
    if (!fc_copy) return;
    memcpy(fc_copy, fc_specs, fc_bytes);
    nvmtl_vk_compute_pipeline_attach_air(p, ll);
    if (!p->native_air_ll) {
        free(fc_copy);
        return;
    }
    p->native_air_fc_specs = fc_copy;
    p->native_air_fc_count = fc_spec_count;
}

static void nvmtl_vk_native_try_air(nvk_pipeline *p, const uint32_t tg[3])
{
    if (!p || !p->native_air_ll || !tg || !tg[0] || !tg[1] || !tg[2]) return;
    if (!nvmtl_air_nir_enabled()) return;
    if (nvmtl_vk_native_find_air_var(p, tg)) return;
    if (p->n_native_air_var >= NVMTL_NATIVE_MAX_AIR_VAR) return;

    nvmtl_native_air_var *av = &p->native_air_var[p->n_native_air_var++];
    memset(av, 0, sizeof *av);
    memcpy(av->tg, tg, sizeof av->tg);

    nvmtl_air_nir_compiled *c = (nvmtl_air_nir_compiled *)calloc(1, sizeof *c);
    if (!c) { av->failed = 1; return; }
    nvmtl_air_nir_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = 1u;
    opts.wave_size = 32u;
    opts.tg[0] = tg[0];
    opts.tg[1] = tg[1];
    opts.tg[2] = tg[2];
    if (p->native_textures) opts.flags |= NVMTL_AIR_NIR_FLAG_TEXTURE;

    char err[256] = {0};
    const int rc = nvmtl_air_nir_compile_ex(
        p->native_air_ll, &opts,
        (const nullarc_air_nir_fc_spec_t *)p->native_air_fc_specs, p->native_air_fc_count, NULL,
        c, err, sizeof err);
    if (rc == NVMTL_AIR_NIR_OK) {
        av->compiled = c;
        av->ready = 1;
        nvlog("native backend: AIR compiler hit for %p tg %ux%ux%u (%zu B ISA, RSRC %08X/%08X/%08X, "
              "user_sgpr %u, layout %s, bindings %s)",
              (void *)p, tg[0], tg[1], tg[2], c->isa_bytes, c->rsrc1, c->rsrc2, c->rsrc3,
              c->user_sgpr_count,
              c->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE ? "arg-table" : "direct",
              c->layout_valid ? "valid" : "missing");
    } else {
        nvmtl_air_nir_compiled_free(c);
        free(c);
        av->failed = 1;
        nvlog("native backend: AIR compiler fallback for %p tg %ux%ux%u -- %s (using existing SPIR-V/RADV path)",
              (void *)p, tg[0], tg[1], tg[2], err[0] ? err : nvmtl_air_nir_status_name(rc));
    }
    p->native_air_compiled = av->compiled;
    p->native_air_tg[0] = tg[0];
    p->native_air_tg[1] = tg[1];
    p->native_air_tg[2] = tg[2];
    p->native_air_attempted = 1;
}

/* ---- Stage 3 Phase 5C: AIR ISA execution plan ----------------------------------------------------------------
 *
 * Builds the runtime-facing AIR layout for one recorded dispatch and validates every binding against the AIR
 * layout contract. Any mismatch (missing binding, wrong scalar size, wrong binding alignment, unscaled compile
 * metadata, tg mismatch, scratch over the GFX11 limit) returns -1, and the commit path falls back to the existing
 * Native Set-0 path (or RADV when that also refuses). */

typedef struct {
    nvmtl_native_air_var       *av;
    nvmtl_native_async_air_layout air;
    uint32_t                    metal_binding[NULLARC_AIR_NIR_MAX_BUFFERS];
} nvmtl_vk_air_plan;

static int nvmtl_vk_native_air_ensure_isa(nvmtl_native_air_var *av)
{
    if (!av || !av->compiled) return -1;
    if (av->isa_gpu_va) return 0;
    if (!g_native_async) return -1;
    const nvmtl_air_nir_compiled *c = (const nvmtl_air_nir_compiled *)av->compiled;
    if (!c->isa || c->isa_bytes == 0 || (c->isa_bytes & 3u) != 0) return -1;
    uint64_t va = 0;
    if (nvmtl_native_async_register_shader(g_native_async, (const uint32_t *)(const void *)c->isa,
                                            (uint32_t)(c->isa_bytes / 4u), &va) != 0 || !va)
        return -1;
    if (va & (NVMTL_PM4_ISA_ALIGN - 1u)) return -1;
    av->isa_gpu_va = va;
    return 0;
}

static int nvmtl_vk_native_air_plan_build(nvk_pipeline *p, const nvmtl_drv_native_dispatch *dd,
                                          const nvmtl_drv_native_rec *rec, nvmtl_vk_air_plan *plan)
{
    if (!p || !dd || !rec || !plan) return -1;
    memset(plan, 0, sizeof *plan);
    if (p->native_other_bindings) return -1;
    nvmtl_native_air_var *av = nvmtl_vk_native_find_air_var(p, dd->tg);
    if (!av || !av->ready || !av->compiled) return -1;
    const nvmtl_air_nir_compiled *c = (const nvmtl_air_nir_compiled *)av->compiled;
    if (c->wave_size != 32u) return -1;
    for (int k = 0; k < 3; k++) {
        if (!c->tg[k] || c->tg[k] != dd->tg[k] || !dd->grid[k]) return -1;
    }

    nvmtl_air_nir_layout lay;
    char err[256] = {0};
    if (nvmtl_air_nir_get_layout(c, &lay, err, sizeof err) != NVMTL_AIR_NIR_OK) return -1;
    if (lay.n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || lay.n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        lay.n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS)
        return -1;
    /* Textures/samplers require the same strict opt-in as the loader (NVMTL_AIR_COMPILER_TEX=1) and must
     * agree with the SPIR-V Set-0 classification. A pure-buffer AIR shader must not carry texture metadata. */
    if (lay.has_textures) {
        if (!(nvmtl_air_nir_textures_enabled() || nvmtl_air_nir_tex3d_enabled()) || !p->native_textures) return -1;
    } else if (p->native_textures) {
        return -1;
    }

    plan->air.arg_abi = lay.arg_abi;
    plan->air.user_sgpr_count = lay.user_sgpr_count;
    plan->air.arg_buffer_bytes = lay.arg_buffer_bytes;
    plan->air.n_buffers = lay.n_buffers;
    plan->air.n_scalars = lay.n_scalars;
    plan->air.n_arg_slots = lay.n_arg_slots;
    memcpy(plan->air.slots, lay.slots, sizeof plan->air.slots);
    plan->air.has_textures = lay.has_textures;
    plan->air.n_textures = lay.n_textures;
    plan->air.n_samplers = lay.n_samplers;
    plan->air.desc_table_sgpr_offset = lay.desc_table_sgpr_offset;
    plan->air.desc_table_bytes = lay.desc_table_bytes;
    plan->air.n_tex_slots = lay.n_tex_slots;

    for (uint32_t k = 0; k < lay.n_buffers; k++) {
        const uint32_t mb = lay.buffer_binding[k];
        if (mb >= NVMTL_DRV_NATIVE_MAX_BUFS) return -1;
        const nvmtl_drv_native_buffer *rb = &rec->buf[mb];
        if (!rb->bound || !rb->host || !rb->size) return -1;
        if (lay.buffer_type_size[k] && rb->size < (size_t)lay.buffer_type_size[k]) return -1;
        const uint32_t al = lay.buffer_type_align[k];
        if (al > 1u && (al & (al - 1u)) == 0u) {
            if (rb->native_buf && rb->native_va) {
                if ((rb->native_va & (uint64_t)(al - 1u)) != 0u) return -1;
            } else if (((uintptr_t)rb->host & (uintptr_t)(al - 1u)) != 0u) {
                return -1;
            }
        }
        plan->metal_binding[k] = mb;
    }
    for (uint32_t k = 0; k < lay.n_scalars; k++) {
        const uint32_t mb = lay.scalar_binding[k];
        if (mb >= NVMTL_DRV_NATIVE_MAX_BUFS) return -1;
        const nvmtl_drv_native_buffer *rb = &rec->buf[mb];
        if (!rb->bound || !rb->host || rb->native_buf) return -1;
        if (lay.scalar_bytes[k] != 4u || rb->size != 4u) return -1;
        uint32_t word = 0;
        memcpy(&word, rb->host, sizeof word);
        plan->air.scalar[k] = word;
    }

    /* Phase 10 opt-in AIR 2D textures/samplers: bind every AIR descriptor-table slot to the recorded
     * Metal texture/sampler state and require exact coverage of the pipeline's Set-0 texture/sampler masks.
     * Any missing, extra or malformed binding abandons AIR and falls back to the SPIR-V path. */
    if (lay.has_textures) {
        if (lay.n_tex_slots == 0u || lay.n_tex_slots > NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS ||
            lay.n_tex_slots > NVMTL_AIR_NIR_MAX_TEX_SLOTS ||
            lay.desc_table_bytes == 0u ||
            lay.desc_table_bytes > NVMTL_NATIVE_ASYNC_TABLE_STRIDE ||
            lay.desc_table_bytes != lay.n_tex_slots * NVMTL_GFX11_TEX_DESC_BYTES)
            return -1;
        uint32_t tex_mask = 0u, stex_mask = 0u, samp_mask = 0u, array_mask = 0u;
        uint32_t seen_t = 0u, seen_s = 0u;
        for (uint32_t k = 0; k < lay.n_tex_slots; k++) {
            const nvmtl_air_nir_tex_slot *ls = &lay.tex_slots[k];
            nvmtl_native_async_air_tex_slot *ps = &plan->air.tex_slots[k];
            ps->metal_index = ls->metal_index;
            ps->table_byte_off = ls->table_byte_off;
            ps->access_write = ls->access_write;
            if (ls->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D ||
                ls->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY) {
                seen_t++;
                const int is_array = ls->kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY;
                const uint32_t mi = ls->metal_index;
                if (mi >= NVMTL_DRV_NATIVE_MAX_TEX) return -1;
                const uint32_t bit = 1u << mi;
                if (!(((p->native_set0_tex_mask | p->native_set0_stex_mask) >> mi) & 1u)) return -1;
                if (ls->access_write && !((p->native_set0_stex_mask >> mi) & 1u)) return -1;
                const uint32_t arr_bit =
                    ((p->native_set0_tex_array_mask | p->native_set0_stex_array_mask) >> mi) & 1u;
                if (is_array ? !arr_bit : arr_bit != 0u) return -1;
                const nvmtl_drv_native_texture *rt = &rec->tex[mi];
                if (!rt->bound || !rt->vk_image || !rt->vk_queue || !rt->metal_tex ||
                    !rt->width || !rt->height || !rt->row_pitch_bytes)
                    return -1;
                uint32_t probe[NVMTL_GFX11_TEX_DESC_DWORDS];
                if (is_array) {
                    if (rt->array_len == 0u || rt->array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) return -1;
                    nvmtl_gfx11_tex2d_array_linear_desc td;
                    memset(&td, 0, sizeof td);
                    td.gpu_va = 0x1000ull;   /* validate-only placeholder: 256B-aligned */
                    td.size_bytes = (uint64_t)rt->row_pitch_bytes * (uint64_t)rt->height *
                                    (uint64_t)rt->array_len;
                    td.format = rt->format;
                    td.width = rt->width;
                    td.height = rt->height;
                    td.array_len = rt->array_len;
                    td.row_pitch_bytes = rt->row_pitch_bytes;
                    if (!td.size_bytes ||
                        nvmtl_pm4_write_gfx11_tex2d_array_linear(&td, probe) != NVMTL_PM4_OK)
                        return -1;
                } else {
                    if (rt->array_len != 0u) return -1;
                    nvmtl_gfx11_tex2d_linear_desc td;
                    memset(&td, 0, sizeof td);
                    td.gpu_va = 0x1000ull;   /* validate-only placeholder: 256B-aligned */
                    td.size_bytes = (uint64_t)rt->row_pitch_bytes * (uint64_t)rt->height;
                    td.format = rt->format;
                    td.width = rt->width;
                    td.height = rt->height;
                    td.row_pitch_bytes = rt->row_pitch_bytes;
                    if (!td.size_bytes || nvmtl_pm4_write_gfx11_tex2d_linear(&td, probe) != NVMTL_PM4_OK)
                        return -1;
                }
                ps->kind = is_array ? NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY
                                    : NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D;
                ps->tex_format = rt->format;
                ps->tex_width = rt->width;
                ps->tex_height = rt->height;
                ps->tex_array_len = rt->array_len;
                ps->tex_row_pitch = rt->row_pitch_bytes;
                tex_mask |= bit;
                if (is_array) array_mask |= bit;
                if ((p->native_set0_stex_mask >> mi) & 1u) stex_mask |= bit;
            } else if (ls->kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER) {
                seen_s++;
                const uint32_t mi = ls->metal_index;
                if (mi >= NVMTL_DRV_NATIVE_MAX_SAMPS) return -1;
                if (!((p->native_set0_samp_mask >> mi) & 1u)) return -1;
                const nvmtl_drv_native_sampler *rs = &rec->samp[mi];
                if (!rs->bound) return -1;
                uint32_t probe[NVMTL_GFX11_SAMP_DESC_DWORDS];
                if (nvmtl_pm4_write_gfx11_sampler(&rs->desc, probe) != NVMTL_PM4_OK) return -1;
                ps->kind = NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER;
                ps->sampler = rs->desc;
                samp_mask |= 1u << mi;
            } else {
                return -1;
            }
        }
        if (seen_t != lay.n_textures || seen_s != lay.n_samplers) return -1;
        if (tex_mask != (p->native_set0_tex_mask | p->native_set0_stex_mask) ||
            stex_mask != p->native_set0_stex_mask ||
            array_mask != (p->native_set0_tex_array_mask | p->native_set0_stex_array_mask) ||
            samp_mask != p->native_set0_samp_mask)
            return -1;
    }

    if (c->scratch_bytes_per_wave) {
        const uint32_t bps = c->scratch_bytes_per_wave;
        if ((bps % NVMTL_GFX11_SCRATCH_GRANULE) != 0u) return -1;
        const uint64_t groups = (uint64_t)dd->grid[0] * dd->grid[1] * dd->grid[2];
        const uint64_t threads = (uint64_t)dd->tg[0] * dd->tg[1] * dd->tg[2];
        const uint64_t waves_per = (threads + 31u) / 32u;
        if (!groups || !waves_per) return -1;
        if (groups > (uint64_t)NVMTL_GFX11_SCRATCH_MAX_WAVES / waves_per) return -1;
        const uint64_t waves = groups * waves_per;
        if (!waves || waves > (uint64_t)NVMTL_GFX11_SCRATCH_MAX_WAVES) return -1;
        const uint64_t stride = (uint64_t)(bps | NVMTL_GFX11_SCRATCH_GRANULE);
        if (waves > UINT64_MAX / stride) return -1;
        const uint64_t sz = waves * stride;
        uint32_t tmpring = 0;
        if (nvmtl_pm4_gfx11_tmpring(bps, sz, &tmpring, NULL) != NVMTL_PM4_OK) return -1;
        plan->air.scratch_bytes_per_wave = bps;
        plan->air.scratch_size = sz;
    } else if (c->scratch_bytes_per_wave == 0u) {
        plan->air.scratch_bytes_per_wave = 0;
        plan->air.scratch_size = 0;
    }
    plan->av = av;
    return 0;
}

static void nvmtl_native_drv_count_fallback(nvmtl_native_fallback why)
{
    if (why >= NVMTL_NATIVE_FALLBACK_REASON_COUNT || why < 0)
        why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    nvmtl_compute_backend_stats_note(&g_compute_backend_stats, why);
}

nvmtl_drv_native_rec *nvmtl_vk_native_rec_new(void)
{
    if (!nvmtl_vk_native_optin_process()) return NULL;
    nvmtl_drv_native_rec *r = (nvmtl_drv_native_rec *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->candidate = 1;
    r->why = NVMTL_NATIVE_OK;
    return r;
}

void nvmtl_vk_native_rec_free(nvmtl_drv_native_rec *rec)
{
    free(rec);
}

void nvmtl_vk_native_rec_note_ineligible(nvmtl_drv_native_rec *rec, nvmtl_native_fallback why)
{
    if (!rec || !rec->candidate) return;
    rec->candidate = 0;
    rec->why = why;
}

void nvmtl_vk_native_rec_note_buffer_p3(nvmtl_drv_native_rec *rec, uint32_t binding, const void *host,
                                        size_t size, uint64_t vmid_a,
                                        void *native_buf, const void *native_host, uint64_t native_va,
                                        uint32_t native_handle, int is_private)
{
    if (!rec) return;
    if (!rec->candidate) return;
    if (binding >= NVMTL_DRV_NATIVE_MAX_BUFS || !host || !size) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    if (is_private) {
        nvmtl_native_p3_reject pre_rej = NVMTL_NATIVE_P3_REJECT_NONE;
        if (!nvmtl_native_p3_check_private_buf(nvmtl_vk_native_p3_optin_process(),
                                               (uint64_t)size, 0ull, native_va, native_handle,
                                               native_host,
                                               native_buf ? nvmtl_vk_native_buf_is_coherent(native_buf) : 0,
                                               &pre_rej)) {
            nvmtl_native_p3_live_stats_note_reject(pre_rej);
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return;
        }
    }
    /* The native batch binds one VMID B BO per Metal binding index for the whole command buffer. If a binding is
     * rebound to different bytes after a dispatch was already recorded, the per-dispatch snapshot would disagree;
     * fail closed to RADV rather than run the earlier dispatch against the new buffer. */
    nvmtl_drv_native_buffer *b = &rec->buf[binding];
    if (b->bound && rec->n_disp > 0 &&
        (b->host != host || b->size != size || b->vmid_a != vmid_a || b->native_buf != native_buf ||
         b->native_va != native_va || b->native_handle != native_handle || b->is_private != (is_private ? 1 : 0))) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    b->host = host;
    b->size = size;
    b->vmid_a = vmid_a;
    b->native_buf = native_buf;
    b->native_host = native_host;
    b->native_va = native_va;
    b->native_handle = native_handle;
    b->is_private = is_private ? 1 : 0;
    b->bound = 1;
}

void nvmtl_vk_native_rec_note_buffer(nvmtl_drv_native_rec *rec, uint32_t binding, const void *host,
                                     size_t size, uint64_t vmid_a,
                                     void *native_buf, const void *native_host, uint64_t native_va,
                                     uint32_t native_handle)
{
    nvmtl_vk_native_rec_note_buffer_p3(rec, binding, host, size, vmid_a,
                                       native_buf, native_host, native_va, native_handle, 0);
}

void nvmtl_vk_native_rec_note_texture_p3(nvmtl_drv_native_rec *rec, uint32_t binding,
                                         void *vk_image, void *vk_queue, void *metal_tex,
                                         nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height,
                                         int writable, int is_private)
{
    if (!rec || !rec->candidate) return;
    if (binding >= NVMTL_DRV_NATIVE_MAX_TEX || !vk_image || !vk_queue || !metal_tex) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    if (is_private && !nvmtl_vk_native_p3_optin_process()) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    /* Phase 12 / P3: plain 2D (mtl_type 2, 1 layer) or 2D-array (mtl_type 3, 1..8192 layers) 1-mip 1-sample
     * 1x1-block textures are eligible; everything else stays fail-closed. */
    const nvk_image *im = (const nvk_image *)vk_image;
    uint32_t array_len = 0u;
    if (im->mtl_type == 2u) {
        if (im->layers != 1u) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
            return;
        }
    } else if (im->mtl_type == 3u) {
        if (im->layers == 0u || im->layers > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
            return;
        }
        array_len = im->layers;
    } else {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    if (im->mips != 1u || im->samples > 1u || im->bw > 1u || im->bh > 1u) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(width, format);
    const uint64_t layers = array_len ? (uint64_t)array_len : 1ull;
    if (!pitch || !height || height > NVMTL_GFX11_TEX_MAX_DIM ||
        (uint64_t)pitch > ((64ull << 20) / layers) / (uint64_t)height) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    nvmtl_drv_native_texture *t = &rec->tex[binding];
    if (t->bound && rec->n_disp > 0 &&
        (t->vk_image != vk_image || t->format != format || t->width != width || t->height != height ||
         t->array_len != array_len || t->writable != (writable ? 1 : 0) ||
         t->is_private != (is_private ? 1 : 0))) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    t->vk_image = vk_image;
    t->vk_queue = vk_queue;
    t->metal_tex = metal_tex;
    t->format = format;
    t->width = width;
    t->height = height;
    t->array_len = array_len;
    t->row_pitch_bytes = pitch;
    t->writable = writable ? 1 : 0;
    t->is_private = is_private ? 1 : 0;
    t->bound = 1;
}

void nvmtl_vk_native_rec_note_texture(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      void *vk_image, void *vk_queue, void *metal_tex,
                                      nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height)
{
    nvmtl_vk_native_rec_note_texture_p3(rec, binding, vk_image, vk_queue, metal_tex, format, width, height, 0, 0);
}

void nvmtl_vk_native_rec_note_sampler(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      const nvmtl_gfx11_sampler_desc *desc)
{
    if (!rec || !rec->candidate) return;
    if (binding >= NVMTL_DRV_NATIVE_MAX_SAMPS || !desc) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    uint32_t probe[4];
    if (nvmtl_pm4_write_gfx11_sampler(desc, probe) != NVMTL_PM4_OK) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    nvmtl_drv_native_sampler *s = &rec->samp[binding];
    if (s->bound && rec->n_disp > 0 && memcmp(&s->desc, desc, sizeof *desc) != 0) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return;
    }
    s->desc = *desc;
    s->bound = 1;
}

void nvmtl_vk_native_rec_note_tg_memory(nvmtl_drv_native_rec *rec, uint32_t index, uint64_t length_bytes)
{
    if (!rec || !rec->candidate) return;
    if (!nvmtl_vk_native_p2_optin_process() && !nvmtl_vk_native_p3_optin_process()) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
        return;
    }
    const nvmtl_native_p2_reject r = nvmtl_native_p2_lds_set(&rec->lds_cur, index, length_bytes,
                                                             NVMTL_NATIVE_P2_LDS_DEFAULT_ALIGN);
    if (r != NVMTL_NATIVE_P2_REJECT_NONE) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
    }
}

static nvmtl_drv_event_slot *nvmtl_drv_event_slot_locked(void *metal, int create)
{
    if (!metal) return NULL;
    for (int i = 0; i < NVMTL_DRV_MAX_EVENTS; i++) {
        if (g_native_drv_events[i].used && g_native_drv_events[i].metal == metal
            && g_native_drv_events[i].ev.initialized) return &g_native_drv_events[i];
    }
    if (!create) return NULL;
    for (int i = 0; i < NVMTL_DRV_MAX_EVENTS; i++) {
        if (!g_native_drv_events[i].used) {
            memset(&g_native_drv_events[i], 0, sizeof g_native_drv_events[i]);
            if (nvmtl_native_event_init(&g_native_drv_events[i].ev) != 0) return NULL;
            g_native_drv_events[i].metal = metal;
            g_native_drv_events[i].used = 1;
            return &g_native_drv_events[i];
        }
    }
    return NULL;
}

void nvmtl_vk_native_rec_note_event(nvmtl_drv_native_rec *rec, int is_signal, void *event, uint64_t value,
                                    int have_signaled, uint64_t signaled)
{
    if (!rec || !rec->candidate) return;
    if (!event) { nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING); return; }
    pthread_mutex_lock(&g_native_drv_events_lock);
    nvmtl_drv_event_slot *slot = nvmtl_drv_event_slot_locked(event, 1);
    if (!slot) {
        pthread_mutex_unlock(&g_native_drv_events_lock);
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    if (have_signaled) nvmtl_native_event_signal(&slot->ev, signaled);
    if (is_signal) {
        if (rec->has_signal) rec->event_overflow = 1;
        else { rec->has_signal = 1; rec->signal_event = event; rec->signal_value = value; }
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (rec->event_overflow) nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return;
    }
    const int satisfied_by_metal = have_signaled && signaled >= value;
    const int satisfied_by_native = slot->promised >= value;
    if (rec->has_wait) rec->event_overflow = 1;
    else if (!satisfied_by_metal && !satisfied_by_native) rec->event_overflow = 1; /* cannot prove ordering on native */
    else { rec->has_wait = 1; rec->wait_event = event; rec->wait_value = value; rec->wait_satisfied = satisfied_by_metal; }
    pthread_mutex_unlock(&g_native_drv_events_lock);
    if (rec->event_overflow) nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
}

void nvmtl_vk_native_event_host_signal(void *event, uint64_t value)
{
    if (!event) return;
    if (!nvmtl_vk_native_optin_process() &&
        !nvmtl_vk_native_render_g2_optin_process() &&
        !nvmtl_vk_native_bus_takeover_optin_process())
        return;
    pthread_mutex_lock(&g_native_drv_events_lock);
    nvmtl_drv_event_slot *slot = nvmtl_drv_event_slot_locked(event, 0);
    if (slot) nvmtl_native_event_signal(&slot->ev, value);
    pthread_mutex_unlock(&g_native_drv_events_lock);
}

int nvmtl_vk_native_rec_record_dispatch(nvmtl_drv_native_rec *rec, void *pipeline,
                                        const uint32_t grid[3], const uint32_t tg[3], int need_barrier)
{
    if (!rec || !pipeline || !grid || !tg) return -1;
    if (!rec->candidate) return -1;
    nvk_pipeline *p = (nvk_pipeline *)pipeline;
    /* Stage 3 Phase 5: strict opt-in AIR compiler attempt (no-op unless both env selectors are active). Any
     * refusal falls back to the existing SPIR-V/RADV path, which is what this function has always routed to. */
    nvmtl_vk_native_try_air(p, tg);
    if (!p->native_eligible) {
        nvmtl_native_fallback why = p->native_refusal < NVMTL_NATIVE_FALLBACK_REASON_COUNT
            ? (nvmtl_native_fallback)p->native_refusal : NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        if (why == NVMTL_NATIVE_OK) why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        nvmtl_vk_native_rec_note_ineligible(rec, why);
        return -1;
    }
    if (rec->n_disp >= NVMTL_DRV_NATIVE_MAX_DISPS) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }
    for (int d = 0; d < 3; d++) {
        if (!grid[d] || !tg[d]) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        /* The native PM4 encoder emits one DISPATCH_DIRECT per dispatch (no chunking) and compiles with
         * SpecId 3 = 0 (no linearization), so a shape radv would chunk or linearize stays on radv. */
        if (g_lim.maxComputeWorkGroupCount[d] && grid[d] > g_lim.maxComputeWorkGroupCount[d]) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        if (g_lim.maxComputeWorkGroupSize[d] && tg[d] > g_lim.maxComputeWorkGroupSize[d]) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
    }
    if (g_lim.maxComputeWorkGroupInvocations &&
        (uint64_t)tg[0] * tg[1] * tg[2] > g_lim.maxComputeWorkGroupInvocations) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }
    if (p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED) {
        for (uint32_t b = 0; b < NVMTL_DRV_NATIVE_MAX_BUFS; b++) {
            if (!((p->native_set0_buf_mask >> b) & 1u)) continue;
            if (!rec->buf[b].bound || !rec->buf[b].host) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
                return -1;
            }
        }
        const uint32_t all_tex = p->native_set0_tex_mask | p->native_set0_stex_mask;
        for (uint32_t t = 0; t < NVMTL_DRV_NATIVE_MAX_TEX; t++) {
            if (!((all_tex >> t) & 1u)) continue;
            if (!rec->tex[t].bound || !rec->tex[t].vk_image || !rec->tex[t].vk_queue) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
                return -1;
            }
        }
        for (uint32_t s = 0; s < NVMTL_DRV_NATIVE_MAX_SAMPS; s++) {
            if (!((p->native_set0_samp_mask >> s) & 1u)) continue;
            if (!rec->samp[s].bound) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
                return -1;
            }
        }
    } else {
        if (p->native_set0_bindings == 0 || p->native_set0_bindings > NVMTL_DRV_NATIVE_MAX_BUFS) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        for (uint32_t b = 0; b < p->native_set0_bindings; b++) {
            if (!rec->buf[b].bound || !rec->buf[b].host) {
                nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
                return -1;
            }
        }
    }
    int p2_lds_enable = 0;
    nvmtl_native_p2_lds_state lds_snap;
    memset(&lds_snap, 0, sizeof lds_snap);
    if (rec->lds_cur.bound_mask != 0u || rec->lds_cur.invalid) {
        if (!nvmtl_vk_native_p2_optin_process() && !nvmtl_vk_native_p3_optin_process()) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
            return -1;
        }
        lds_snap = rec->lds_cur;
        if (nvmtl_native_p2_lds_pack(&lds_snap, p->native_lds_bytes) != NVMTL_NATIVE_P2_REJECT_NONE) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
            return -1;
        }
        p2_lds_enable = 1;
    }
    const uint32_t i = rec->n_disp;
    nvmtl_drv_native_dispatch *d = &rec->disp[i];
    memset(d, 0, sizeof *d);
    d->pipeline = pipeline;
    for (int k = 0; k < 3; k++) { d->grid[k] = grid[k]; d->tg[k] = tg[k]; }
    d->need_barrier = need_barrier ? 1 : 0;
    d->p2_lds_enable = p2_lds_enable;
    if (p2_lds_enable) d->p2_lds = lds_snap;
    d->same_pipeline = i > 0 && rec->disp[i - 1].pipeline == pipeline &&
                       rec->disp[i - 1].tg[0] == tg[0] && rec->disp[i - 1].tg[1] == tg[1] &&
                       rec->disp[i - 1].tg[2] == tg[2] &&
                       rec->disp[i - 1].p2_lds_enable == d->p2_lds_enable &&
                       (!d->p2_lds_enable ||
                        rec->disp[i - 1].p2_lds.total_lds_bytes == d->p2_lds.total_lds_bytes);
    rec->n_disp++;
    return 0;
}

/* P1: record one PKT3_DISPATCH_INDIRECT dispatch. The args buffer is the P0 persistent VMID B zero-copy BO of
 * the Metal MTLBuffer: every descriptor rule is checked fail-closed here and again by the encoder, so a
 * missing/unmapped/unaligned/out-of-bounds buffer, a bad threadgroup shape, or a pipeline whose push constants
 * depend on the (GPU-only) grid latches the command buffer ineligible with a counted reason instead of emitting
 * an indirect packet. */
int nvmtl_vk_native_rec_record_dispatch_indirect(nvmtl_drv_native_rec *rec, void *pipeline,
                                                 const uint32_t tg[3], int need_barrier,
                                                 void *native_buf, const void *native_host,
                                                 uint64_t native_va, uint64_t native_size,
                                                 uint32_t native_handle, uint64_t vmid_a,
                                                 uint32_t offset)
{
    if (!rec) return -1;
    if (!rec->candidate) return -1;
    if (!pipeline || !tg || !native_buf || !native_host || !native_va || !native_size || !native_handle) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    nvk_pipeline *p = (nvk_pipeline *)pipeline;
    if (!p->native_eligible) {
        nvmtl_native_fallback why = p->native_refusal < NVMTL_NATIVE_FALLBACK_REASON_COUNT
            ? (nvmtl_native_fallback)p->native_refusal : NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        if (why == NVMTL_NATIVE_OK) why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        nvmtl_vk_native_rec_note_ineligible(rec, why);
        return -1;
    }
    if (rec->n_disp >= NVMTL_DRV_NATIVE_MAX_DISPS) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }
    /* GFX11 threadgroup limits plus the device-reported limits. The grid comes from the buffer on the GPU, so
     * only the CPU-known threadgroup shape can be checked here. */
    uint64_t invocations = 1;
    for (int d = 0; d < 3; d++) {
        if (!tg[d] || tg[d] > NVMTL_GFX11_MAX_TG_DIM ||
            (g_lim.maxComputeWorkGroupSize[d] && tg[d] > g_lim.maxComputeWorkGroupSize[d])) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
            return -1;
        }
        invocations *= (uint64_t)tg[d];
    }
    if (invocations > (uint64_t)NVMTL_GFX11_MAX_TG_INVOCATIONS ||
        (g_lim.maxComputeWorkGroupInvocations && invocations > g_lim.maxComputeWorkGroupInvocations)) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    /* Non-zero 4-byte-aligned GPU VA, 4-byte-aligned offset, offset + 12 <= buffer size, no overflow. */
    if (nvmtl_pm4_validate_indirect(native_va, native_size, offset, tg) != NVMTL_PM4_OK) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    /* The grid is GPU-only, so the driver cannot fill metal2vulkan's grid-derived push constants
     * (threads[0..2], groups[9..11]); a shader reading them must stay on RADV. */
    if (p->native_pc_mask & ~NVMTL_DRV_NATIVE_PC_INDIRECT_MASK) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    /* P2: indirect dispatch remains pure-buffer Set-0 only for now; fail closed on mixed texture pipelines. */
    if (p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_TEXTURE);
        return -1;
    }
    if (p->native_set0_bindings == 0 || p->native_set0_bindings > NVMTL_DRV_NATIVE_MAX_BUFS) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }
    for (uint32_t b = 0; b < p->native_set0_bindings; b++) {
        if (!rec->buf[b].bound || !rec->buf[b].host) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
    }
    int p2_lds_enable = 0;
    nvmtl_native_p2_lds_state lds_snap;
    memset(&lds_snap, 0, sizeof lds_snap);
    if (rec->lds_cur.bound_mask != 0u || rec->lds_cur.invalid) {
        if (!nvmtl_vk_native_p2_optin_process() && !nvmtl_vk_native_p3_optin_process()) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
            return -1;
        }
        lds_snap = rec->lds_cur;
        if (nvmtl_native_p2_lds_pack(&lds_snap, p->native_lds_bytes) != NVMTL_NATIVE_P2_REJECT_NONE) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
            return -1;
        }
        p2_lds_enable = 1;
    }
    const uint32_t i = rec->n_disp;
    nvmtl_drv_native_dispatch *d = &rec->disp[i];
    memset(d, 0, sizeof *d);
    d->pipeline = pipeline;
    for (int k = 0; k < 3; k++) { d->grid[k] = 0; d->tg[k] = tg[k]; }
    d->need_barrier = need_barrier ? 1 : 0;
    d->p2_lds_enable = p2_lds_enable;
    if (p2_lds_enable) d->p2_lds = lds_snap;
    d->same_pipeline = i > 0 && rec->disp[i - 1].pipeline == pipeline &&
                       rec->disp[i - 1].tg[0] == tg[0] && rec->disp[i - 1].tg[1] == tg[1] &&
                       rec->disp[i - 1].tg[2] == tg[2] &&
                       rec->disp[i - 1].p2_lds_enable == d->p2_lds_enable &&
                       (!d->p2_lds_enable ||
                        rec->disp[i - 1].p2_lds.total_lds_bytes == d->p2_lds.total_lds_bytes);
    d->indirect = 1;
    d->indirect_native_buf = native_buf;
    d->indirect_native_host = native_host;
    d->indirect_va = native_va;
    d->indirect_size = native_size;
    d->indirect_vmid_a = vmid_a;
    d->indirect_handle = native_handle;
    d->indirect_offset = offset;
    rec->n_disp++;
    return 0;
}

static int nvmtl_vk_native_ensure_open(void)
{
    if (g_native_async) return 1;
    nvmtl_phxn_c *tc = NULL;
    char err[160] = {0};
    if (!nvmtl_phxn_c_open(&tc, err, sizeof err)) {
        nvlog("native commit: cannot open PhxBringup: %s", err[0] ? err : "unknown");
        return 0;
    }
    if (!nvmtl_phxn_c_enable_high_window(tc)) {
        nvlog("native commit: kernel reports no usable high GPUVM window");
        nvmtl_phxn_c_close(tc);
        return 0;
    }
    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(tc, &info)) {
        nvmtl_phxn_c_close(tc);
        return 0;
    }
    nvmtl_pm4_transport t;
    if (!nvmtl_phxn_c_transport_ops(tc, &t)) {
        nvmtl_phxn_c_close(tc);
        return 0;
    }
    const nvmtl_native_async_maps maps = {
        nvmtl_phxn_c_alloc_window_cb, nvmtl_phxn_c_map_cb, tc
    };
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, info.va_low_first, info.va_low_last,
                                info.va_high_first, info.va_high_last, 2000000000ull) != 0) {
        nvlog("native commit: async runtime open failed");
        nvmtl_phxn_c_close(tc);
        return 0;
    }
    g_native_phxn = tc;
    g_native_async = rt;
    nvlog("native commit: async runtime opened (kext build %u, vmid %u, low 0x%llx..0x%llx high 0x%llx..0x%llx)",
          info.kext_build, info.vmid, (unsigned long long)info.va_low_first,
          (unsigned long long)info.va_low_last, (unsigned long long)info.va_high_first,
          (unsigned long long)info.va_high_last);
    return 1;
}

uint64_t nvmtl_vk_native_phxn_connection(void)
{
    if (!nvmtl_vk_native_any_optin_process()) return 0ull;
    pthread_mutex_lock(&g_native_drv_lock);
    const int ok = nvmtl_vk_native_ensure_open();
    const uint64_t conn = (ok && g_native_phxn) ? nvmtl_phxn_c_connection(g_native_phxn) : 0ull;
    pthread_mutex_unlock(&g_native_drv_lock);
    return conn;
}

/* ---- P0 zero-copy: persistent VMID B BOs for Shared MTLBuffers ------------------------------------------------
 *
 * One nvmtl_native_buf exists per plain StorageModeShared MTLBuffer (<= 64 MiB) in an opt-in native process.
 * It owns the VMID B BO and the nvmtl_buf_coh state machine. The RADV VkBuffer/VkDeviceMemory stays alive and is
 * still the VMID A fallback (and its address is still what the native poison list registers). All state and the
 * drain condition live under g_native_buf_lock; the BO allocation/free itself goes through the transport's own
 * thread-safe lock outside it. */

typedef struct nvmtl_native_buf {
    nvmtl_buf_coh coh;
    uint32_t handle;
    uint64_t va;
    void    *host;       /* VMID B CPU map; also what -[MTLBuffer contents] returns */
    void    *radv_map;   /* VMID A CPU map (nvk_buffer.map) */
    size_t   size;       /* logical MTLBuffer length */
    int      owner_gone;
    int      is_private; /* P3 opt-in: 1 when backing a bounded MTLStorageModePrivate buffer */
    int      is_g2_private; /* Item 275: 1 when backing a G2 private mirror (A-authoritative, read-only B) */
    int      is_g2_managed; /* Item 287: 1 when backing a G2 Managed snapshot mirror (shadow snapshot, read-only B) */
    int      desync;     /* fail-closed: 1 if a RADV boundary needed a copy with no CPU-mappable RADV alias */
    int      is_g2_surface; /* Wave 16 W16-NM3: dedicated VMID-B plane for a G2 depth/stencil/color/sampled surface */
    uint32_t desync_logged; /* Wave 18C (Item 273): bounded per-plane desync diagnostic lines emitted */
    nvmtl_g2_pmirror g2p;   /* Item 275: Private G2 mirror state (unused for Shared/P3/G2-surface backings) */
    nvmtl_g2_mmirror g2m;   /* Item 287: Managed G2 snapshot mirror state (unused for other backings) */
} nvmtl_native_buf;

static pthread_mutex_t g_native_buf_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_native_buf_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_native_g2_coh_radv_boundaries;
static uint64_t g_native_g2_coh_desync_rejects;
static uint64_t g_native_g2_coh_desync_recoveries;

void nvmtl_vk_native_coh_stats(uint64_t *radv_boundaries, uint64_t *desync_rejects)
{
    if (radv_boundaries) *radv_boundaries = __atomic_load_n(&g_native_g2_coh_radv_boundaries, __ATOMIC_ACQUIRE);
    if (desync_rejects) *desync_rejects = __atomic_load_n(&g_native_g2_coh_desync_rejects, __ATOMIC_ACQUIRE);
}

/* Wave 17 W17-NM1: additive overwrite-aware desync recovery counter (existing keys unchanged). */
void nvmtl_vk_native_coh_recovery_stats(uint64_t *desync_recoveries)
{
    if (desync_recoveries)
        *desync_recoveries = __atomic_load_n(&g_native_g2_coh_desync_recoveries, __ATOMIC_ACQUIRE);
}

void nvmtl_vk_native_coh_note_desync_reject(void)
{
    (void)__atomic_fetch_add(&g_native_g2_coh_desync_rejects, 1ull, __ATOMIC_RELAXED);
}

/* Wave 18C (Item 273): under NVMTL_RENDER_G2_LOG=1, log the exact offending plane at each G2 commit
 * desync-reject site: plane index, role derived from the CB plane usage flags (overwrite / unsafe / unknown),
 * desync latch, coherency state, in-flight refs and whether overwrite recovery was eligible. No raw GPU VA is
 * ever logged. Bounded/rate-limited to prevent log spam. */
static void nvmtl_vk_g2_desync_reject_log(const char *site, uint32_t plane_index, void *nb,
                                          const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                          int allow_overwrite)
{
    if (!nvmtl_g2_runtime_log_enabled()) return;
    static _Atomic uint32_t logged;
    const uint32_t n = atomic_fetch_add(&logged, 1u) + 1u;
    if (n > 16u && (n & 63u) != 0u) return;
    uint32_t flags = 0u;
    const int listed = nvmtl_g2_plane_lookup(planes, n_planes, nb, &flags);
    const char *role = !listed ? "unknown"
                     : (((flags & NVMTL_G2_PLANE_F_OVERWRITE) != 0u &&
                         (flags & NVMTL_G2_PLANE_F_UNSAFE) == 0u) ? "overwrite"
                        : ((flags & NVMTL_G2_PLANE_F_UNSAFE) != 0u ? "unsafe" : "other"));
    int desync = -1;
    nvmtl_coh_state state = NVMTL_COH_BOTH_CLEAN;
    uint32_t nref = 0u, rref = 0u;
    nvmtl_native_buf *b = (nvmtl_native_buf *)nb;
    if (b) {
        pthread_mutex_lock(&g_native_buf_lock);
        desync = b->desync;
        state = b->coh.state;
        nref = b->coh.in_flight_native_refs;
        rref = b->coh.in_flight_radv_refs;
        pthread_mutex_unlock(&g_native_buf_lock);
    }
    char line[384];
    (void)snprintf(line, sizeof line,
                   "nvmtl-g2: coh desync reject site=%s plane=%u role=%s desync=%d coh=%s "
                   "in_flight_native=%u in_flight_radv=%u allow_overwrite=%d",
                   site, plane_index, role, desync, b ? nvmtl_coh_state_name(state) : "?",
                   nref, rref, allow_overwrite ? 1 : 0);
    line[sizeof line - 1u] = '\0';
    nvmtl_g2_runtime_log_line(line);
}

static void native_buf_free_resources(nvmtl_native_buf *nb)
{
    if (!nb) return;
    nvmtl_phxn_c *tc = g_native_phxn;
    if (tc && nb->handle) (void)nvmtl_phxn_c_bo_free(tc, nb->handle);
    free(nb);
}

static void *native_buf_create_impl(void *radv_map, size_t size, int is_private)
{
    nvmtl_phxn_c *tc = NULL;
    pthread_mutex_lock(&g_native_drv_lock);
    if (nvmtl_vk_native_ensure_open()) tc = g_native_phxn;
    pthread_mutex_unlock(&g_native_drv_lock);
    if (!tc) return NULL;

    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!nvmtl_phxn_c_bo_alloc(tc, (uint64_t)size, 4096u, 0, 0, &h, &va, &got)) {
        static int said; if (!said++) nvlog("native zero-copy: VMID B BO allocation refused; buffers stay staged");
        return NULL;
    }
    void *host = nvmtl_phxn_c_bo_cpu_map(tc, h);
    if (!host || got < size) {
        (void)nvmtl_phxn_c_bo_free(tc, h);
        return NULL;
    }
    nvmtl_native_buf *nb = (nvmtl_native_buf *)calloc(1, sizeof *nb);
    if (!nb) {
        (void)nvmtl_phxn_c_bo_free(tc, h);
        return NULL;
    }
    nb->handle = h;
    nb->va = va;
    nb->host = host;
    nb->radv_map = radv_map;
    nb->size = size;
    nb->is_private = is_private ? 1 : 0;
    nvmtl_coh_init(&nb->coh);
    /* Seed B from A (the zero-filled/just-created RADV backing) so both copies start identical: the buffer enters
     * BOTH_CLEAN and a RADV submission before any native or CPU use copies nothing. */
    if (radv_map) memcpy(host, radv_map, size);
    else memset(host, 0, size);
    nvmtl_coh_mark_both_clean(&nb->coh);
    return nb;
}

void *nvmtl_vk_native_buf_create(void *owner, void *radv_map, size_t size)
{
    (void)owner;
    if (!nvmtl_vk_native_any_optin_process()) return NULL;
    if (!nvmtl_native_buf_eligible(1, 1, 1, (uint64_t)size)) return NULL;
    if (!radv_map || !size) return NULL;
    void *nb = native_buf_create_impl(radv_map, size, 0);
    if (nb) {
        static int said;
        if (!said++) nvlog("native zero-copy: Shared MTLBuffers get persistent VMID B BOs (<= %llu MiB); RADV fallback kept in VMID A",
                           (unsigned long long)(NVMTL_NATIVE_BUF_MAX_BYTES >> 20));
    }
    return nb;
}

void *nvmtl_vk_native_buf_create_private(void *owner, void *radv_map, size_t size)
{
    (void)owner;
    if (!nvmtl_vk_native_p3_optin_process()) return NULL;
    if (!nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, (uint64_t)size)) return NULL;
    if (!radv_map || !size) return NULL;
    void *nb = native_buf_create_impl(radv_map, size, 1);
    if (nb) {
        static int said;
        if (!said++) nvlog("native P3: bounded Private MTLBuffers get persistent VMID B BOs (<= %llu MiB) with A<->B coherency",
                           (unsigned long long)(NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES >> 20));
    }
    return nb;
}

/* Item 275 (G2-PB1): allocate the bounded VMID-B read-only mirror for a host-mapped Private buffer.
 * The RADV host-visible VMID-A mapping is authoritative; the mirror starts CLEAN because
 * native_buf_create_impl() seeded B from A. No compute/P3 gate is consulted. */
void *nvmtl_vk_native_buf_create_g2_private(void *owner, void *radv_map, size_t size)
{
    (void)owner;
    if (!nvmtl_vk_native_render_g2_private_buf_optin_process()) return NULL;
    if (!nvmtl_g2_pmirror_eligible(1, 1, 1, (uint64_t)size)) return NULL;
    if (!radv_map || !size) return NULL;
    nvmtl_native_buf *nb = (nvmtl_native_buf *)native_buf_create_impl(radv_map, size, 1);
    if (!nb) return NULL;
    nb->is_g2_private = 1;
    const nvmtl_g2_pmirror_status st = nvmtl_g2_pmirror_init(
        &nb->g2p, 1, radv_map, nb->host, nb->va, (uint64_t)size, (uint64_t)size);
    if (st != NVMTL_G2_PMIRROR_OK) {
        native_buf_free_resources(nb);
        return NULL;
    }
    static int said;
    if (!said++) nvlog("native G2 private: bounded Private MTLBuffers get an A-authoritative host-alias -> VMID B read-only mirror (<= %llu MiB)",
                       (unsigned long long)(NVMTL_G2_PMIRROR_MAX_BYTES >> 20));
    return nb;
}

/* Item 287 (G2-MB1): allocate the bounded, ordered VMID-B snapshot mirror for a Managed buffer.
 * `shadow_host` is the Managed CPU shadow (also the RADV VMID-A upload source). Creation seeds B
 * from the already-settled shadow exactly once and starts CLEAN; later refresh is an ordered
 * exclusive snapshot in nvmtl_g2_mmirror_prepare_native_read(). NEVER copied at bind time. */
void *nvmtl_vk_native_buf_create_g2_managed(void *owner, void *shadow_host, size_t size)
{
    (void)owner;
    if (!nvmtl_vk_native_render_g2_managed_buf_optin_process()) return NULL;
    if (!nvmtl_g2_mmirror_eligible(1, 1, 1, (uint64_t)size)) return NULL;
    if (!shadow_host || !size) return NULL;
    nvmtl_native_buf *nb = (nvmtl_native_buf *)native_buf_create_impl(shadow_host, size, 0);
    if (!nb) return NULL;
    /* RADV VMID-A stays authoritative for RADV; the generic Shared coherency machine and its
     * radv_map copies are not used for a Managed G2 snapshot mirror. */
    nb->radv_map = NULL;
    nb->is_g2_managed = 1;
    const nvmtl_g2_mmirror_status st = nvmtl_g2_mmirror_init(
        &nb->g2m, 1, shadow_host, nb->host, nb->va, (uint64_t)size, (uint64_t)size);
    if (st != NVMTL_G2_MMIRROR_OK) {
        native_buf_free_resources(nb);
        return NULL;
    }
    static int said;
    if (!said++) nvlog("native G2 managed: bounded Managed MTLBuffers get a shadow -> VMID B read-only snapshot mirror (<= %llu MiB)",
                       (unsigned long long)(NVMTL_G2_MMIRROR_MAX_BYTES >> 20));
    return nb;
}

void *nvmtl_vk_native_buf_create_g2_surface(size_t size, uint32_t align)
{
    if (!nvmtl_vk_native_render_g2_optin_process()) return NULL;
    if (size == 0u || size > (size_t)NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return NULL;
    /* Wave 17 W17-NM1 I-ALIGN: accept any power-of-two align >= 256 (including the 1x color planner's
     * 256-byte minimum) and always allocate at >= 64 KiB so the returned VA satisfies the DB/SW alignment
     * rule. Plain private 1x color textures therefore receive a coherent _g2NativeBuf. */
    uint32_t eff_align = 0u;
    if (nvmtl_g2_surface_align_resolve(align, &eff_align) != 0 || eff_align == 0u) return NULL;
    if (eff_align < NVMTL_G2_DEPTH_BASE_ALIGN) eff_align = NVMTL_G2_DEPTH_BASE_ALIGN;

    nvmtl_phxn_c *tc = NULL;
    pthread_mutex_lock(&g_native_drv_lock);
    if (nvmtl_vk_native_ensure_open()) tc = g_native_phxn;
    pthread_mutex_unlock(&g_native_drv_lock);
    if (!tc) return NULL;

    uint32_t h = 0u;
    uint64_t va = 0ull, got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(tc, (uint64_t)size, eff_align, 0u, 0, &h, &va, &got) ||
        got < (uint64_t)size || va == 0ull || (va & ((uint64_t)eff_align - 1ull)) != 0ull) {
        if (h) (void)nvmtl_phxn_c_bo_free(tc, h);
        return NULL;
    }
    void *host = nvmtl_phxn_c_bo_cpu_map(tc, h);
    if (!host) {
        (void)nvmtl_phxn_c_bo_free(tc, h);
        return NULL;
    }
    nvmtl_native_buf *nb = (nvmtl_native_buf *)calloc(1, sizeof *nb);
    if (!nb) {
        (void)nvmtl_phxn_c_bo_free(tc, h);
        return NULL;
    }
    nb->handle = h;
    nb->va = va;
    nb->host = host;
    nb->radv_map = NULL;
    nb->size = size;
    nb->is_private = 1;
    nb->is_g2_surface = 1;
    nvmtl_coh_init(&nb->coh);
    memset(host, 0, size);
    nvmtl_coh_mark_both_clean(&nb->coh);
    return nb;
}

int nvmtl_vk_native_buf_is_coherent(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return 0;
    pthread_mutex_lock(&g_native_buf_lock);
    int ok = !nb->desync && nb->va != 0u && nb->handle != 0u && nb->host != NULL;
    /* Wave 16 W16-NM3: a G2 surface plane is native-usable only when the coherency policy allows it
     * (clear desync latch and no live RADV-boundary reference). */
    if (ok && nb->is_g2_surface) ok = nvmtl_g2_coh_native_usable(&nb->coh, nb->desync);
    /* Item 275: a Private G2 mirror is usable only while CLEAN and not sticky-desynced; a DIRTY
     * mirror must be refreshed by acquire before this check. */
    if (ok && nb->is_g2_private) ok = nvmtl_g2_pmirror_is_clean(&nb->g2p);
    /* Item 287: a Managed snapshot mirror is usable only while CLEAN and not sticky-desynced. */
    if (ok && nb->is_g2_managed) ok = nvmtl_g2_mmirror_is_clean(&nb->g2m);
    pthread_mutex_unlock(&g_native_buf_lock);
    return ok;
}

void *nvmtl_vk_native_buf_host(void *p) { nvmtl_native_buf *nb = (nvmtl_native_buf *)p; return nb ? nb->host : NULL; }
uint64_t nvmtl_vk_native_buf_va(void *p) { nvmtl_native_buf *nb = (nvmtl_native_buf *)p; return nb ? nb->va : 0; }
uint32_t nvmtl_vk_native_buf_handle(void *p) { nvmtl_native_buf *nb = (nvmtl_native_buf *)p; return nb ? nb->handle : 0; }
uint64_t nvmtl_vk_native_buf_size(void *p) { nvmtl_native_buf *nb = (nvmtl_native_buf *)p; return nb ? (uint64_t)nb->size : 0ull; }
void *nvmtl_vk_native_buf_g2_private_mirror(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    return (nb && nb->is_g2_private) ? (void *)&nb->g2p : NULL;
}
int nvmtl_vk_native_buf_is_g2_private(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    return (nb && nb->is_g2_private) ? 1 : 0;
}
void *nvmtl_vk_native_buf_g2_managed_mirror(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    return (nb && nb->is_g2_managed) ? (void *)&nb->g2m : NULL;
}
int nvmtl_vk_native_buf_is_g2_managed(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    return (nb && nb->is_g2_managed) ? 1 : 0;
}
void nvmtl_vk_native_buf_g2_managed_shadow_modified(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_managed) {
        (void)nvmtl_g2_mmirror_mark_shadow_modified(&nb->g2m);
        /* A shadow change while the mirror is already DESYNC stays DESYNC. */
        if (nb->g2m.sticky_desync) nb->desync = 1;
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
}

void nvmtl_vk_native_buf_touch(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        /* A CPU write to B would break A-authority; refuse and latch sticky DESYNC. */
        const nvmtl_g2_pmirror_status st = nvmtl_g2_pmirror_native_write(&nb->g2p, 0ull, nb->size);
        nb->desync = 1;
        const uint32_t log_at = nb->desync_logged;
        if (log_at < 2u) nb->desync_logged++;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (log_at < 2u)
            nvlog("native G2 private: CPU touch refused (%s); native mirror latched DESYNC",
                  nvmtl_g2_pmirror_status_name(st));
        return;
    }
    if (nb->is_g2_managed) {
        /* Item 287: B is a read-only snapshot; CPU updates go through the Managed shadow. */
        const nvmtl_g2_mmirror_status st = nvmtl_g2_mmirror_native_write(&nb->g2m, 0ull, nb->size);
        nb->desync = 1;
        const uint32_t log_at = nb->desync_logged;
        if (log_at < 2u) nb->desync_logged++;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (log_at < 2u)
            nvlog("native G2 managed: CPU touch of VMID-B refused (%s); snapshot mirror latched DESYNC",
                  nvmtl_g2_mmirror_status_name(st));
        return;
    }
    nvmtl_coh_mark_native(&nb->coh);
    pthread_mutex_unlock(&g_native_buf_lock);
}

/* Wave 17 integration (Item 269): a CPU upload (replaceRegion:) wrote identical bytes into BOTH the RADV
 * VkImage (via the existing upload path) and the VMID-B plane (host copy), so A and B are coherent again.
 * For a G2 surface plane this only marks BOTH_CLEAN when the sticky desync latch is clear; a desynced plane
 * stays fail-closed until an overwrite-aware recovery commits.
 * Wave 18C (Item 273): full_plane != 0 (caller positively proved level 0 / all layers / full width x height)
 * with no in-flight native or RADV reference clears the sticky desync latch and restores BOTH_CLEAN: the
 * upload re-established A/B coherence. Partial uploads (full_plane == 0) keep the fail-closed latch. */
void nvmtl_vk_native_buf_mark_cpu_upload_ex(void *p, int full_plane)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int cleared = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        /* Item 275: no CPU upload exists for a Private G2 mirror; A is authoritative and a CPU
         * write attempt is refused/sticky fail-closed. */
        uint32_t log_at = nb->desync_logged;
        (void)nvmtl_g2_pmirror_native_write(&nb->g2p, 0ull, nb->size);
        nb->desync = 1;
        if (log_at < 2u) nb->desync_logged++;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (log_at < 2u) nvlog("native G2 private: CPU upload refused; native mirror latched DESYNC");
        return;
    }
    if (nb->is_g2_managed) {
        /* Item 287: no CPU upload exists for a Managed snapshot mirror; the shadow is the only
         * CPU update source. Refuse and latch sticky DESYNC without touching B. */
        const nvmtl_g2_mmirror_status st = nvmtl_g2_mmirror_native_write(&nb->g2m, 0ull, nb->size);
        nb->desync = 1;
        const uint32_t log_at = nb->desync_logged;
        if (log_at < 2u) nb->desync_logged++;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (log_at < 2u)
            nvlog("native G2 managed: CPU upload refused (%s); snapshot mirror latched DESYNC",
                  nvmtl_g2_mmirror_status_name(st));
        return;
    }
    if (nb->is_g2_surface) {
        if (full_plane && nvmtl_coh_mark_full_cpu_upload(&nb->coh)) {
            if (nb->desync) {
                nb->desync = 0;
                cleared = 1;
            }
        } else if (!nb->desync) {
            nvmtl_coh_mark_both_clean(&nb->coh);
        }
    } else if (nb->radv_map) {
        memcpy(nb->radv_map, nb->host, nb->size);
        nvmtl_coh_mark_both_clean(&nb->coh);
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (cleared && nvmtl_g2_runtime_log_enabled()) {
        static _Atomic uint32_t cleared_logs;
        const uint32_t n = atomic_fetch_add(&cleared_logs, 1u) + 1u;
        if (n <= 16u || (n & 63u) == 0u) {
            char line[256];
            (void)snprintf(line, sizeof line,
                           "nvmtl-g2: coh full-plane cpu upload cleared sticky desync g2_surface=1 coh=BOTH_CLEAN");
            line[sizeof line - 1u] = '\0';
            nvmtl_g2_runtime_log_line(line);
        }
    }
}

void nvmtl_vk_native_buf_mark_cpu_upload(void *p)
{
    /* Backwards-compatible fail-closed entry: partial upload never clears sticky desync. */
    nvmtl_vk_native_buf_mark_cpu_upload_ex(p, 0);
}

void nvmtl_vk_native_buf_acquire_ex(void *p, int allow_overwrite, int *recovered);
void nvmtl_vk_native_buf_g2_overwrite_commit(void *p);

void nvmtl_vk_native_buf_acquire(void *p)
{
    nvmtl_vk_native_buf_acquire_ex(p, 0, NULL);
}

/* Wave 17 W17-NM1: overwrite-aware acquire. When `allow_overwrite` is non-zero and the G2 surface plane is
 * desynced with no live RADV reference, acquire the native reference without touching the sticky desync latch
 * and report *recovered = 1. The latch is cleared only by nvmtl_vk_native_buf_g2_overwrite_commit() after the
 * native clear/overwrite actually submitted. */
void nvmtl_vk_native_buf_acquire_ex(void *p, int allow_overwrite, int *recovered)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (recovered) *recovered = 0;
    if (!nb) return;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        while (nb->g2p.radv_refs > 0u)
            pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
        const nvmtl_g2_pmirror_status pst = nvmtl_g2_pmirror_prepare_native_read(
            &nb->g2p, nb->g2p.b_va, nb->g2p.len, 0ull);
        if (pst != NVMTL_G2_PMIRROR_OK) {
            nb->desync = 1;
            uint32_t log_at = nb->desync_logged;
            if (log_at < 2u) nb->desync_logged++;
            pthread_cond_broadcast(&g_native_buf_cond);
            pthread_mutex_unlock(&g_native_buf_lock);
            if (log_at < 2u)
                nvlog("native G2 private: mirror refresh refused (%s); native use fails closed",
                      nvmtl_g2_pmirror_status_name(pst));
            return;
        }
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        return;
    }
    if (nb->is_g2_managed) {
        /* Item 287 ordered snapshot/ownership contract: wait for RADV references to drain, and
         * when a shadow snapshot is required, wait until every prior native read has retired so
         * the shadow is never copied into B while an earlier RADV/native reference is live. */
        while (nb->g2m.radv_refs > 0u ||
               (nvmtl_g2_mmirror_snapshot_required(&nb->g2m) && nb->g2m.native_read_refs > 0u))
            pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
        const nvmtl_g2_mmirror_status mst = nvmtl_g2_mmirror_prepare_native_read(
            &nb->g2m, nb->g2m.b_va, nb->g2m.len, 0ull);
        if (mst != NVMTL_G2_MMIRROR_OK) {
            nb->desync = 1;
            uint32_t log_at = nb->desync_logged;
            if (log_at < 2u) nb->desync_logged++;
            pthread_cond_broadcast(&g_native_buf_cond);
            pthread_mutex_unlock(&g_native_buf_lock);
            if (log_at < 2u)
                nvlog("native G2 managed: snapshot mirror acquire refused (%s); native use fails closed",
                      nvmtl_g2_mmirror_status_name(mst));
            return;
        }
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        return;
    }
    while (nb->coh.in_flight_radv_refs > 0)
        pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
    if (nb->is_g2_surface) {
        if (allow_overwrite && nvmtl_g2_coh_overwrite_recoverable(&nb->coh, nb->desync)) {
            nvmtl_g2_coh_overwrite_acquire(&nb->coh);
            if (recovered) *recovered = 1;
        } else {
            /* Wave 16 W16-NM3: G2 depth/stencil/color/sampled planes are VMID-B-only (radv_map == NULL). A RADV-dirty
             * plane cannot be synchronized back, so the policy latches desync and the G2 commit refuses fail-closed. */
            const nvmtl_g2_surface_coh_action act =
                nvmtl_g2_coh_native_acquire(&nb->coh, nb->radv_map != NULL, &nb->desync);
            if (act == NVMTL_G2_COH_COPY_A_TO_B && nb->radv_map) {
                memcpy(nb->host, nb->radv_map, nb->size);
                nvmtl_coh_native_synced(&nb->coh);
            }
        }
    } else {
        const int need = nvmtl_coh_native_acquire(&nb->coh);
        if (need) {
            if (nb->radv_map) {
                memcpy(nb->host, nb->radv_map, nb->size);
                nvmtl_coh_native_synced(&nb->coh);
            } else {
                nb->desync = 1;
            }
        }
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
}

/* Wave 17 W17-NM1: the native full-overwrite/clear for a recovered plane executed and was submitted. */
void nvmtl_vk_native_buf_g2_overwrite_commit(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int logged = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_surface) {
        const int was = nb->desync;
        nvmtl_g2_coh_overwrite_committed(&nb->coh, &nb->desync);
        if (was && !nb->desync) {
            (void)__atomic_fetch_add(&g_native_g2_coh_desync_recoveries, 1ull, __ATOMIC_RELAXED);
            logged = 1;
        }
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (logged) {
        static int said;
        if (!said++) nvlog("native G2 surface coherency: overwrite-aware desync recovery committed "
                           "(full-overwrite attachment, no live RADV alias)");
    }
}

void nvmtl_vk_native_buf_release(void *p, int ok)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int free_it = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        nvmtl_g2_pmirror_native_read_release(&nb->g2p);
        if (nb->owner_gone && nvmtl_g2_pmirror_refs_idle(&nb->g2p)) free_it = 1;
    } else if (nb->is_g2_managed) {
        nvmtl_g2_mmirror_native_read_release(&nb->g2m);
        if (nb->owner_gone && nvmtl_g2_mmirror_refs_idle(&nb->g2m)) free_it = 1;
    } else {
        (void)nvmtl_coh_native_release(&nb->coh, ok ? 1 : 0);
        if (nb->owner_gone && nvmtl_coh_should_free(&nb->coh)) free_it = 1;
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (free_it) native_buf_free_resources(nb);
}

/* Wave 18C (Item 273): bounded per-plane RADV-boundary diagnostic for a newly latched G2 desync.
 * Logs the plane's coherency state and refs (never a raw GPU VA) under NVMTL_RENDER_G2_LOG=1. */
static void nvmtl_vk_g2_coh_latch_log(const char *site, nvmtl_native_buf *nb, int has_alias,
                                      int act, int radv_wrote)
{
    if (!nb || !nvmtl_g2_runtime_log_enabled()) return;
    if (nb->desync_logged >= 2u) return;
    nb->desync_logged++;
    char line[320];
    (void)snprintf(line, sizeof line,
                   "nvmtl-g2: coh desync latch site=%s g2_surface=%d coh=%s desync=%d "
                   "in_flight_native=%u in_flight_radv=%u has_alias=%d act=%d radv_wrote=%d",
                   site, nb->is_g2_surface, nvmtl_coh_state_name(nb->coh.state), nb->desync,
                   nb->coh.in_flight_native_refs, nb->coh.in_flight_radv_refs,
                   has_alias ? 1 : 0, act, radv_wrote);
    line[sizeof line - 1u] = '\0';
    nvmtl_g2_runtime_log_line(line);
}

void nvmtl_vk_native_buf_before_radv(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        /* Item 275: A is authoritative, so a RADV boundary never copies B -> A. Wait for native
         * reads to drain (B is immutable while read) and hold a RADV reference until after_radv. */
        while (nb->g2p.native_read_refs > 0u)
            pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
        const nvmtl_g2_pmirror_status pst = nvmtl_g2_pmirror_radv_begin(&nb->g2p);
        if (pst != NVMTL_G2_PMIRROR_OK && pst != NVMTL_G2_PMIRROR_ERR_BUSY) nb->desync = 1;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (pst != NVMTL_G2_PMIRROR_OK && pst != NVMTL_G2_PMIRROR_ERR_BUSY)
            nvlog("native G2 private: RADV boundary reference refused (%s)",
                  nvmtl_g2_pmirror_status_name(pst));
        return;
    }
    if (nb->is_g2_managed) {
        /* Item 287: drain prior native reads, then hold a RADV reference. No copy happens here;
         * the shadow upload to VMID-A remains the existing Managed presubmit path. */
        while (nb->g2m.native_read_refs > 0u)
            pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
        const nvmtl_g2_mmirror_status mst = nvmtl_g2_mmirror_radv_begin(&nb->g2m);
        if (mst != NVMTL_G2_MMIRROR_OK && mst != NVMTL_G2_MMIRROR_ERR_BUSY) {
            nb->desync = 1;
            (void)nvmtl_g2_mmirror_latch(&nb->g2m, NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS);
        }
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (mst != NVMTL_G2_MMIRROR_OK && mst != NVMTL_G2_MMIRROR_ERR_BUSY)
            nvlog("native G2 managed: RADV boundary reference refused (%s)",
                  nvmtl_g2_mmirror_status_name(mst));
        return;
    }
    while (nb->coh.in_flight_native_refs > 0)
        pthread_cond_wait(&g_native_buf_cond, &g_native_buf_lock);
    int log_latch = 0;
    int log_alias = 0;
    int log_act = 0;
    if (nb->is_g2_surface) {
        (void)__atomic_fetch_add(&g_native_g2_coh_radv_boundaries, 1ull, __ATOMIC_RELAXED);
        const int was_desync = nb->desync;
        const nvmtl_g2_surface_coh_action act =
            nvmtl_g2_coh_radv_before(&nb->coh, nb->radv_map != NULL, &nb->desync);
        if (act == NVMTL_G2_COH_COPY_B_TO_A && nb->radv_map) {
            memcpy(nb->radv_map, nb->host, nb->size);
            nvmtl_coh_radv_synced(&nb->coh);
        } else if (act == NVMTL_G2_COH_FAIL_CLOSED && !was_desync) {
            static int said; if (!said++) nvlog("native G2 surface coherency: RADV boundary on a VMID-B-only plane; "
                                                "native reuse fails closed to RADV (desync latched)");
            if (nb->desync && nb->desync_logged < 2u) {
                log_latch = 1;
                log_alias = (nb->radv_map != NULL);
                log_act = (int)act;
            }
        }
    } else {
        const int need = nvmtl_coh_radv_acquire(&nb->coh);
        if (need == 1) {
            if (nb->radv_map) {
                memcpy(nb->radv_map, nb->host, nb->size);
                nvmtl_coh_radv_synced(&nb->coh);
            } else {
                nb->desync = 1;
            }
        }
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (log_latch) nvmtl_vk_g2_coh_latch_log("before_radv", nb, log_alias, log_act, -1);
}

void nvmtl_vk_native_buf_after_radv_ex(void *p, int ok, int radv_wrote)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int free_it = 0;
    int log_latch = 0;
    int log_alias = 0;
    int log_act = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        /* Item 275: A is authoritative. A write completion marks the mirror DIRTY (one-way
         * A -> B refresh happens at native acquire); no B -> A writeback is ever attempted. */
        (void)nvmtl_g2_pmirror_radv_end(&nb->g2p, ok ? 1 : 0, radv_wrote ? 1 : 0);
        if (nb->owner_gone && nvmtl_g2_pmirror_refs_idle(&nb->g2p)) free_it = 1;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (free_it) native_buf_free_resources(nb);
        return;
    }
    if (nb->is_g2_managed) {
        /* Item 287: any potentially writing or failed RADV submission makes the shadow match
         * ambiguous; radv_end() latches sticky DESYNC. Read-only proven accesses stay usable. */
        const nvmtl_g2_mmirror_status mst =
            nvmtl_g2_mmirror_radv_end(&nb->g2m, ok ? 1 : 0, radv_wrote ? 1 : 0);
        if (nb->g2m.sticky_desync) nb->desync = 1;
        if (nb->g2m.sticky_desync && nb->desync_logged < 2u && mst != NVMTL_G2_MMIRROR_OK) {
            nb->desync_logged++;
            if (nvmtl_g2_runtime_log_enabled()) {
                char line[256];
                (void)snprintf(line, sizeof line,
                               "nvmtl-g2: managed mirror desync site=after_radv coh=%s ok=%d radv_wrote=%d refs=%u/%u",
                               nvmtl_g2_mmirror_state_name(nb->g2m.state), ok ? 1 : 0,
                               radv_wrote ? 1 : 0, nb->g2m.radv_refs, nb->g2m.native_read_refs);
                line[sizeof line - 1u] = '\0';
                nvmtl_g2_runtime_log_line(line);
            }
        }
        if (nb->owner_gone && nvmtl_g2_mmirror_refs_idle(&nb->g2m)) free_it = 1;
        pthread_cond_broadcast(&g_native_buf_cond);
        pthread_mutex_unlock(&g_native_buf_lock);
        if (free_it) native_buf_free_resources(nb);
        return;
    }
    if (nb->is_g2_surface) {
        const int was_desync = nb->desync;
        const nvmtl_g2_surface_coh_action act =
            nvmtl_g2_coh_radv_after(&nb->coh, (ok && radv_wrote) ? 1 : 0, nb->radv_map != NULL, &nb->desync);
        if (act == NVMTL_G2_COH_COPY_A_TO_B && nb->radv_map) {
            memcpy(nb->host, nb->radv_map, nb->size);
            nvmtl_coh_radv_writeback_done(&nb->coh);
        }
        if (nb->desync && !was_desync && nb->desync_logged < 2u) {
            log_latch = 1;
            log_alias = (nb->radv_map != NULL);
            log_act = (int)act;
        }
    } else {
        const int need = nvmtl_coh_radv_release(&nb->coh, ok ? 1 : 0);
        if (need) {
            if (nb->radv_map) {
                memcpy(nb->host, nb->radv_map, nb->size);
                nvmtl_coh_radv_writeback_done(&nb->coh);
            } else {
                nb->desync = 1;
            }
        }
    }
    if (nb->owner_gone && nvmtl_coh_should_free(&nb->coh)) free_it = 1;
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (log_latch) nvmtl_vk_g2_coh_latch_log("after_radv", nb, log_alias, log_act, (ok && radv_wrote) ? 1 : 0);
    if (free_it) native_buf_free_resources(nb);
}

void nvmtl_vk_native_buf_after_radv(void *p, int ok)
{
    /* Backwards-compatible conservative entry: an unclassified RADV access is treated as a write. */
    nvmtl_vk_native_buf_after_radv_ex(p, ok, 1);
}

void nvmtl_vk_native_buf_abort_radv(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int free_it = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    if (nb->is_g2_private) {
        nvmtl_g2_pmirror_radv_abort(&nb->g2p);
        if (nb->owner_gone && nvmtl_g2_pmirror_refs_idle(&nb->g2p)) free_it = 1;
    } else if (nb->is_g2_managed) {
        nvmtl_g2_mmirror_radv_abort(&nb->g2m);
        if (nb->owner_gone && nvmtl_g2_mmirror_refs_idle(&nb->g2m)) free_it = 1;
    } else if (nb->is_g2_surface) nvmtl_g2_coh_radv_abort(&nb->coh, &nb->desync);
    else nvmtl_coh_radv_abort(&nb->coh);
    if (!nb->is_g2_private && !nb->is_g2_managed && nb->owner_gone && nvmtl_coh_should_free(&nb->coh)) free_it = 1;
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (free_it) native_buf_free_resources(nb);
}

void nvmtl_vk_native_buf_owner_released(void *p)
{
    nvmtl_native_buf *nb = (nvmtl_native_buf *)p;
    if (!nb) return;
    int free_it = 0;
    pthread_mutex_lock(&g_native_buf_lock);
    nb->owner_gone = 1;
    if (nb->is_g2_private) {
        /* Item 275: the owner's RADV backing is about to retire/park. Never let a later refresh
         * read a stale A alias; in-flight native reads only touch the pinned B BO. */
        nb->g2p.a_host = NULL;
        if (nvmtl_g2_pmirror_refs_idle(&nb->g2p)) free_it = 1;
    } else if (nb->is_g2_managed) {
        /* Item 287: the Managed shadow is about to retire with the owner; a later snapshot must
         * never read it. In-flight native reads only touch the pinned B BO. */
        nvmtl_g2_mmirror_owner_released(&nb->g2m);
        if (nvmtl_g2_mmirror_refs_idle(&nb->g2m)) free_it = 1;
    } else {
        const int can = nvmtl_coh_request_free(&nb->coh);
        if (can && nvmtl_coh_should_free(&nb->coh)) free_it = 1;
    }
    pthread_cond_broadcast(&g_native_buf_cond);
    pthread_mutex_unlock(&g_native_buf_lock);
    if (free_it) native_buf_free_resources(nb);
}

static nvmtl_native_var *nvmtl_vk_native_find_var(nvk_pipeline *p, const uint32_t tg[3])
{
    if (!p) return NULL;
    for (uint32_t i = 0; i < p->n_native_var && i < NVMTL_NATIVE_MAX_VAR; i++) {
        nvmtl_native_var *v = &p->native_var[i];
        if (v->tg[0] == tg[0] && v->tg[1] == tg[1] && v->tg[2] == tg[2]) return v;
    }
    return NULL;
}

/* Compile the gfx1103 native ISA for one (pipeline, threadgroup shape) from the un-lowered Set-0 SPIR-V, against a
 * private clean descriptor layout (bindings 0..N-1 storage buffers, 16 bytes each in the Set-0 table) and an empty
 * pipeline cache, then register the ISA in the VMID B arena. Caller holds g_native_drv_lock. Each variant is cached
 * on the pipeline; a refusal is cached too so later command buffers fall back without recompiling. */
static int nvmtl_vk_native_compile_var(nvk_pipeline *p, const uint32_t tg[3])
{
    if (!p || !p->native_spv || !p->native_spv_len || !tg || !tg[0] || !tg[1] || !tg[2]) return -1;
    /* A threadgroup over a per-dimension limit runs LINEARIZED through SpecId 3 on radv; the native module is
     * compiled with SpecId 3 = 0, so such a dispatch stays on radv rather than run the wrong local size. */
    const uint32_t *wl = g_lim.maxComputeWorkGroupSize;
    if (wl[0] && (tg[0] > wl[0] || tg[1] > wl[1] || tg[2] > wl[2])) return -1;
    if (g_lim.maxComputeWorkGroupInvocations &&
        (uint64_t)tg[0] * tg[1] * tg[2] > g_lim.maxComputeWorkGroupInvocations) return -1;
    nvmtl_native_var *have = nvmtl_vk_native_find_var(p, tg);
    if (have) return have->ready ? 0 : -1;
    if (p->n_native_var >= NVMTL_NATIVE_MAX_VAR) return -1;
    const int is_mixed = (p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED);
    const uint32_t nbind = p->native_set0_bindings;
    if (!g_dev || !g_native_async) return -1;
    if (!is_mixed && (nbind == 0 || nbind > NVMTL_ABI_NBUF)) return -1;
    if (!pvkCreateShaderModule || !pvkDestroyShaderModule || !pvkCreateDescriptorSetLayout ||
        !pvkDestroyDescriptorSetLayout || !pvkCreatePipelineLayout || !pvkDestroyPipelineLayout ||
        !pvkCreateComputePipelines || !pvkDestroyPipeline || !pvkCreatePipelineCache ||
        !pvkDestroyPipelineCache || !pvkGetPipelineCacheData) return -1;

    VkShaderModule mod = VK_NULL_HANDLE;
    VkDescriptorSetLayout setl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    uint8_t *blob = NULL;
    uint32_t *isa = NULL;
    uint32_t isa_dwords = 0, r1 = 0, r2 = 0, r3 = 0;
    uint32_t user_sgpr = 0, set0_ptr_sgprs = 0, set0_user_sgpr = 0, lds_bytes = 0;
    uint32_t cs_state_sgprs = 0, cs_state_user_sgpr = 0;
    uint32_t eff_pc_mask = 0u, eff_pc_count = 0u;
    int rc = -1;

    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                     (size_t)p->native_spv_len, (const uint32_t *)p->native_spv };
    if (pvkCreateShaderModule(g_dev, &smi, NULL, &mod) != VK_SUCCESS) goto done;

    VkDescriptorSetLayoutBinding bind[NVMTL_SET0_MIXED_MAX_ENTRIES];
    uint32_t n_dsl_bind = 0u;
    if (is_mixed) {
        for (uint32_t k = 0u; k < NVMTL_ABI_NBUF; k++) {
            if (!((p->native_set0_buf_mask >> k) & 1u)) continue;
            if (n_dsl_bind >= NVMTL_SET0_MIXED_MAX_ENTRIES) goto done;
            bind[n_dsl_bind++] = (VkDescriptorSetLayoutBinding){
                k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL
            };
        }
        for (uint32_t k = 0u; k < NVMTL_ABI_NATIVE_MAX_TEX; k++) {
            if (!((p->native_set0_tex_mask >> k) & 1u)) continue;
            if (n_dsl_bind >= NVMTL_SET0_MIXED_MAX_ENTRIES) goto done;
            bind[n_dsl_bind++] = (VkDescriptorSetLayoutBinding){
                NVMTL_ABI_TEX_BINDING_BASE + k, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u,
                VK_SHADER_STAGE_COMPUTE_BIT, NULL
            };
        }
        for (uint32_t k = 0u; k < NVMTL_ABI_NATIVE_MAX_SAMP; k++) {
            if (!((p->native_set0_samp_mask >> k) & 1u)) continue;
            if (n_dsl_bind >= NVMTL_SET0_MIXED_MAX_ENTRIES) goto done;
            bind[n_dsl_bind++] = (VkDescriptorSetLayoutBinding){
                NVMTL_ABI_SAMP_BINDING_BASE + k, VK_DESCRIPTOR_TYPE_SAMPLER, 1u,
                VK_SHADER_STAGE_COMPUTE_BIT, NULL
            };
        }
        for (uint32_t k = 0u; k < NVMTL_ABI_NATIVE_MAX_TEX; k++) {
            if (!((p->native_set0_stex_mask >> k) & 1u)) continue;
            if (n_dsl_bind >= NVMTL_SET0_MIXED_MAX_ENTRIES) goto done;
            bind[n_dsl_bind++] = (VkDescriptorSetLayoutBinding){
                NVMTL_ABI_STEX_BINDING_NUMBER + k, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                VK_SHADER_STAGE_COMPUTE_BIT, NULL
            };
        }
        if (n_dsl_bind == 0u) goto done;
    } else {
        for (uint32_t k = 0; k < nbind; k++)
            bind[n_dsl_bind++] = (VkDescriptorSetLayoutBinding){ k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                                                                 VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    }
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0,
                                              n_dsl_bind, bind };
    if (pvkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &setl) != VK_SUCCESS) goto done;

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &setl, 1, &pcr };
    if (pvkCreatePipelineLayout(g_dev, &plci, NULL, &pl) != VK_SUCCESS) goto done;

    VkPipelineCacheCreateInfo pcci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL };
    if (pvkCreatePipelineCache(g_dev, &pcci, NULL, &cache) != VK_SUCCESS) goto done;

    uint32_t sd[4] = { tg[0], tg[1], tg[2], 0u };
    VkSpecializationMapEntry me[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } };
    VkSpecializationInfo si = { 4, me, 16, sd };
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, 0 };
    uint32_t wsize = 0; int wfull = 0;
    const int want_pin = nvmtl_wave_pin(&g_wave, tg, 0, &wsize, &wfull);
    if (want_pin) rss.requiredSubgroupSize = wsize;
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, want_pin ? &rss : NULL,
          want_pin && wfull ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0,
          VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", &si },
        pl, VK_NULL_HANDLE, -1 };
    VkResult pr = pvkCreateComputePipelines(g_dev, cache, 1, &cpi, NULL, &pipe);
    if (pr != VK_SUCCESS && want_pin) {
        if (pipe) { pvkDestroyPipeline(g_dev, pipe, NULL); pipe = VK_NULL_HANDLE; }
        pvkDestroyPipelineCache(g_dev, cache, NULL); cache = VK_NULL_HANDLE;
        VkPipelineCache retry_cache = VK_NULL_HANDLE;
        const VkResult cr = pvkCreatePipelineCache(g_dev, &pcci, NULL, &retry_cache);
        cache = cr == VK_SUCCESS ? retry_cache : VK_NULL_HANDLE;
        if (cr != VK_SUCCESS) goto done;
        cpi.stage.pNext = NULL;
        cpi.stage.flags = 0;
        pr = pvkCreateComputePipelines(g_dev, cache, 1, &cpi, NULL, &pipe);
    }
    if (pr != VK_SUCCESS || !pipe) goto done;

    size_t sz = 0;
    if (pvkGetPipelineCacheData(g_dev, cache, &sz, NULL) != VK_SUCCESS || !sz || sz > (4u << 20)) goto done;
    blob = (uint8_t *)malloc(sz);
    if (!blob) goto done;
    size_t got = sz;
    if (pvkGetPipelineCacheData(g_dev, cache, &got, blob) != VK_SUCCESS || !got) goto done;

    nvmtl_radv_extraction ex;
    if (nvmtl_radv_extract(blob, got, &ex) != NVMTL_RADV_OK || ex.shader_objects != 1u) goto done;
    if (!ex.abi.vgpr_encoding_matches_wave32) goto done;
    if (!ex.abi.have_userdata_locations) goto done;
    if (ex.abi.set0_num_sgprs != 1u && ex.abi.set0_num_sgprs != 2u) goto done;
    if (ex.abi.set0_sgpr_idx != 0) goto done;
    /* W8-C1b: the compiled binary's inline push-constant mask is authoritative. A shader whose SPIR-V references a
     * multi-lane builtin that partially survives (e.g. p3_quant_matmul_gemv's uint2 gid, only .y live) lists all
     * lanes in its OpAccessChains, but RADV/ACO eliminates the dead lane's load and packs only the live members.
     * Reconcile the static mask with the compiler's packed mask and count instead of refusing a valid kernel. */
    if (!ex.abi.have_inline_pc_mask) goto done;
    if ((ex.abi.inline_push_constant_mask >> 32) != 0ULL) goto done;
    if (!nvmtl_native_abi_reconcile_pc_mask(p->native_pc_mask,
                                            (uint32_t)ex.abi.inline_push_constant_mask,
                                            ex.abi.pc_num_sgprs, &eff_pc_mask, &eff_pc_count)) goto done;
    if (ex.abi.pc_num_sgprs != eff_pc_count) goto done;
    if (ex.abi.pc_num_sgprs > 0u && ex.abi.pc_sgpr_idx != (int32_t)ex.abi.set0_num_sgprs) goto done;
    if (ex.abi.cs_state_num_sgprs > 1u) goto done;
    if (ex.abi.cs_state_num_sgprs == 1u &&
        ex.abi.cs_state_sgpr_idx != (int32_t)(ex.abi.set0_num_sgprs + ex.abi.pc_num_sgprs)) goto done;
    {
        nvmtl_native_shader_facts nf;
        if (!nvmtl_native_facts_from_spirv_ex(p->native_spv, p->native_spv_len,
                                              nvmtl_vk_native_2darray_allowed(), &nf)) goto done;
        const nvmtl_native_abi_kind got_kind = nvmtl_native_abi_classify(&nf);
        if (is_mixed) {
            if (got_kind != NVMTL_NATIVE_ABI_SET0_MIXED) goto done;
            if (nf.set0_storage_mask != p->native_set0_buf_mask ||
                nf.set0_sampled_mask != p->native_set0_tex_mask ||
                nf.set0_storage_tex_mask != p->native_set0_stex_mask ||
                nf.set0_sampled_array_mask != p->native_set0_tex_array_mask ||
                nf.set0_storage_array_mask != p->native_set0_stex_array_mask ||
                nf.set0_sampler_mask != p->native_set0_samp_mask) goto done;
        } else {
            if (got_kind != NVMTL_NATIVE_ABI_SET0_STORAGE) goto done;
            if (nf.set0_storage_buffers != p->native_set0_bindings) goto done;
        }
        if (nf.pc_scalar_mask != p->native_pc_mask || nf.pc_scalar_used != p->native_pc_count) goto done;
        /* Effective packed layout: the live members RADV actually placed in user data. */
        nf.pc_scalar_mask = eff_pc_mask;
        nf.pc_scalar_used = eff_pc_count;
        nf.wave32 = ex.abi.vgpr_encoding_matches_wave32;
        nf.user_sgpr = ex.abi.user_sgpr;
        nf.lds_bytes = ex.abi.lds_size_decoded;
        nf.isa_256_aligned = 1;
        nf.set0_ptr_sgprs = ex.abi.set0_num_sgprs;
        nf.set0_user_sgpr = (uint32_t)ex.abi.set0_sgpr_idx;
        nf.cs_state_sgprs = ex.abi.cs_state_num_sgprs;
        nf.cs_state_user_sgpr = ex.abi.cs_state_num_sgprs ? (uint32_t)ex.abi.cs_state_sgpr_idx : 0u;
        if (nvmtl_native_abi_eligible(&nf) != NVMTL_NATIVE_OK) goto done;
        user_sgpr = ex.abi.user_sgpr;
        set0_ptr_sgprs = ex.abi.set0_num_sgprs;
        set0_user_sgpr = (uint32_t)ex.abi.set0_sgpr_idx;
        cs_state_sgprs = ex.abi.cs_state_num_sgprs;
        cs_state_user_sgpr = ex.abi.cs_state_num_sgprs ? (uint32_t)ex.abi.cs_state_sgpr_idx : 0u;
        lds_bytes = ex.abi.lds_size_decoded;
    }
    if (ex.shader.isa_bytes == 0 || (ex.shader.isa_bytes & 3u)) goto done;
    isa_dwords = ex.shader.isa_bytes / 4u;
    isa = (uint32_t *)malloc(ex.shader.isa_bytes);
    if (!isa) goto done;
    memcpy(isa, ex.shader.isa, ex.shader.isa_bytes);
    r1 = ex.shader.rsrc1; r2 = ex.shader.rsrc2; r3 = ex.shader.rsrc3;

done:
    if (pipe) pvkDestroyPipeline(g_dev, pipe, NULL);
    if (cache) pvkDestroyPipelineCache(g_dev, cache, NULL);
    if (pl) pvkDestroyPipelineLayout(g_dev, pl, NULL);
    if (setl) pvkDestroyDescriptorSetLayout(g_dev, setl, NULL);
    if (mod) pvkDestroyShaderModule(g_dev, mod, NULL);
    free(blob);
    if (isa) {
        uint64_t isa_va = 0;
        if (nvmtl_native_async_register_shader(g_native_async, isa, isa_dwords, &isa_va) == 0 && isa_va) {
            nvmtl_native_var *v = &p->native_var[p->n_native_var++];
            memset(v, 0, sizeof *v);
            v->tg[0] = tg[0]; v->tg[1] = tg[1]; v->tg[2] = tg[2];
            v->isa = isa; v->isa_dwords = isa_dwords; v->isa_gpu_va = isa_va;
            v->rsrc1 = r1; v->rsrc2 = r2; v->rsrc3 = r3;
            v->user_sgpr = user_sgpr; v->set0_ptr_sgprs = set0_ptr_sgprs;
            v->set0_user_sgpr = set0_user_sgpr; v->cs_state_sgprs = cs_state_sgprs;
            v->cs_state_user_sgpr = cs_state_user_sgpr; v->lds_bytes = lds_bytes;
            v->pc_mask = eff_pc_mask; v->pc_count = eff_pc_count;
            v->ready = 1;
            p->native_set0_ptr_sgprs = set0_ptr_sgprs;
            p->native_set0_user_sgpr = set0_user_sgpr;
            p->native_user_sgpr = user_sgpr;
            p->native_lds_bytes = lds_bytes;
            if (!p->native_isa_gpu_va) p->native_isa_gpu_va = isa_va;
            nvlog("native backend: pipeline %p tg %ux%ux%u eligible %s (%u Set-0 buffers, tex 0x%x/stex 0x%x/samp 0x%x, %u pc words, cs_state %u, USER_SGPR %u, ISA %u dwords)",
                  (void *)p, tg[0], tg[1], tg[2],
                  is_mixed ? "SET0_MIXED" : "SET0_STORAGE",
                  p->native_set0_bindings, p->native_set0_tex_mask, p->native_set0_stex_mask,
                  p->native_set0_samp_mask, eff_pc_count, cs_state_sgprs, user_sgpr, isa_dwords);
            isa = NULL;
            rc = 0;
        }
    }
    if (isa) free(isa);
    if (rc != 0 && p->n_native_var < NVMTL_NATIVE_MAX_VAR) {
        nvmtl_native_var *v = &p->native_var[p->n_native_var++];
        memset(v, 0, sizeof *v);
        v->tg[0] = tg[0]; v->tg[1] = tg[1]; v->tg[2] = tg[2];
        v->failed = 1;
    }
    if (rc != 0)
        nvlog("native backend: pipeline %p tg %ux%ux%u native Set-0 ISA compile/extract REFUSED -- radv fallback",
              (void *)p, tg[0], tg[1], tg[2]);
    return rc;
}

#define NVMTL_DRV_DONE_POOL 64
typedef struct {
    void     *host;          /* 256B-pitch-aligned linear pixel staging buffer (malloc'd, freed on retire) */
    void     *vk_image;      /* nvk_image* for storage writeback */
    void     *vk_queue;      /* nvk_queue* for storage writeback */
    void     *metal_tex;     /* CFRetain'd NVMTLTexture* kept alive until writeback finishes */
    uint32_t  row_pitch_bytes;
    uint32_t  array_len;     /* 0 = plain 2D; 1..8192 = 2D-array layers */
    size_t    slice_bytes;   /* bytes per layer in host staging buffer */
    int       writeback;     /* 1 = storage image: write back to vk_image on NVMTL_PM4_OK */
} nvmtl_drv_tex_stage;

typedef struct {
    nvmtl_drv_complete_fn fn;
    void *user;
    void *signal_metal;
    uint64_t signal_value;
    void *native_bufs[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_native_bufs;
    nvmtl_drv_tex_stage tex_stages[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_tex_stages;
    uint32_t render_bo_handles[16]; /* Item 166: per-submit render BOs freed on retirement */
    uint32_t n_render_bos;
    nvmtl_iosurface_vmidb_cache *iosurf_caches[NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES];
    nvmtl_iosurface_vmidb_lease  iosurf_leases[NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES];
    uint32_t n_iosurf_leases;
    int heap;
    int pool_idx;
} nvmtl_drv_done_ctx;

static nvmtl_drv_done_ctx g_native_done_pool[NVMTL_DRV_DONE_POOL];
static int g_native_done_used[NVMTL_DRV_DONE_POOL];
static uint64_t g_native_vmid_refusals_seen;

static nvmtl_drv_done_ctx *nvmtl_drv_done_ctx_alloc(void)
{
    for (uint32_t i = 0; i < NVMTL_DRV_DONE_POOL; i++) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_native_done_used[i], &expected, 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            nvmtl_drv_done_ctx *c = &g_native_done_pool[i];
            memset(c, 0, sizeof *c);
            c->pool_idx = (int)i;
            return c;
        }
    }
    nvmtl_drv_done_ctx *c = (nvmtl_drv_done_ctx *)calloc(1, sizeof *c);
    if (c) { c->heap = 1; c->pool_idx = -1; }
    return c;
}

static void nvmtl_drv_set_metal_event(void *event, uint64_t value)
{
    if (!event) return;
    nvmtl_vk_native_event_host_signal(event, value);
    id obj = (__bridge id)event;
    SEL sel = sel_registerName("setSignaledValue:");
    if ([(id)obj respondsToSelector:sel])
        ((void (*)(id, SEL, uint64_t))objc_msgSend)(obj, sel, value);
}

static void nvmtl_drv_done_trampoline(void *u, uint64_t seqno, nvmtl_pm4_status status)
{
    nvmtl_drv_done_ctx *c = (nvmtl_drv_done_ctx *)u;
    if (!c) return;
    /* Release zero-copy native references BEFORE the user callback: a completion callback that commits a RADV
     * command buffer touching the same MTLBuffer can then drain immediately and never waits on itself. */
    for (uint32_t i = 0; i < c->n_native_bufs; i++)
        nvmtl_vk_native_buf_release(c->native_bufs[i], status == NVMTL_PM4_OK);
    c->n_native_bufs = 0;
    if (c->n_render_bos) {
        nvmtl_phxn_c *tc = g_native_phxn;
        if (tc) {
            for (uint32_t i = 0; i < c->n_render_bos; i++)
                if (c->render_bo_handles[i]) (void)nvmtl_phxn_c_bo_free(tc, c->render_bo_handles[i]);
        }
        c->n_render_bos = 0;
    }
    if (c->n_iosurf_leases) {
        for (uint32_t i = 0; i < c->n_iosurf_leases; i++) {
            if (c->iosurf_caches[i] && c->iosurf_leases[i].entry_id != 0ull) {
                nvmtl_iosurface_vmidb_release(c->iosurf_caches[i], &c->iosurf_leases[i]);
            }
        }
        c->n_iosurf_leases = 0;
    }
    /* P2: drain any staged storage texture outputs back into their RADV nvk_image before releasing host buffers
     * and the retained Metal textures. */
    for (uint32_t i = 0; i < c->n_tex_stages; i++) {
        nvmtl_drv_tex_stage *ts = &c->tex_stages[i];
        if (status == NVMTL_PM4_OK && ts->writeback && ts->host && ts->vk_image && ts->vk_queue) {
            if (ts->array_len != 0u && ts->slice_bytes != 0u) {
                nvk_image *im = (nvk_image *)ts->vk_image;
                for (uint32_t l = 0; l < ts->array_len; l++) {
                    if (nvmtl_vk_image_write_region_level_layer(
                            (nvk_queue *)ts->vk_queue, im,
                            (const uint8_t *)ts->host + (size_t)l * ts->slice_bytes,
                            (size_t)ts->row_pitch_bytes, 0, 0, im->w, im->h, 0, l) != 0)
                        break;
                }
            } else {
                (void)nvmtl_vk_image_write((nvk_queue *)ts->vk_queue, (nvk_image *)ts->vk_image,
                                           ts->host, (size_t)ts->row_pitch_bytes);
            }
        }
        free(ts->host);
        if (ts->metal_tex) CFRelease(ts->metal_tex);
        memset(ts, 0, sizeof *ts);
    }
    c->n_tex_stages = 0;
    if (status == NVMTL_PM4_OK && c->signal_metal) nvmtl_drv_set_metal_event(c->signal_metal, c->signal_value);
    /* The Metal event is retained by nvmtl_vk_native_commit for exactly this window, so the message above can never
     * reach a deallocated MTLSharedEvent. Balance that retain after the last use, before the completion callback
     * (which may itself drop the app's last reference to the command buffer). */
    if (c->signal_metal) CFRelease(c->signal_metal);
    c->signal_metal = NULL;
    nvmtl_drv_complete_fn fn = c->fn;
    void *user = c->user;
    const int heap = c->heap;
    const int idx = c->pool_idx;
    if (heap) free(c);
    else if (idx >= 0 && idx < NVMTL_DRV_DONE_POOL) __atomic_store_n(&g_native_done_used[idx], 0, __ATOMIC_RELEASE);
    if (fn) fn(user, seqno, status);
}

int nvmtl_vk_native_commit(nvmtl_drv_native_rec *rec, nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!rec) { nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_DISABLED); return -1; }
    if (!rec->candidate || rec->n_disp == 0) {
        nvmtl_native_fallback why = rec->why;
        if (why == NVMTL_NATIVE_OK) why = NVMTL_NATIVE_FALLBACK_DISABLED;
        nvmtl_native_drv_count_fallback(why);
        return -1;
    }

    pthread_mutex_lock(&g_native_drv_lock);
    if (!nvmtl_vk_native_optin_process()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_DISABLED);
        return -1;
    }
    if (!nvmtl_vk_native_ensure_open()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return -1;
    }
    /* No per-commit poll here: the async retirement thread already drains slots and the submit path only waits on
     * backpressure when the 16-slot ring is full. Calling poll() from the commit thread contended on retire_lock
     * with the retirement thread's blocking wait_seq and added a zero-timeout WAITSEQ syscall to every CB. */

    /* Stage 3 Phase 5C: strict opt-in AIR ISA execution. Only when the AIR compiler is selected and the Wave32
     * interlock is explicitly set; any layout/binding/scratch mismatch abandons the AIR plan and falls through to
     * the existing Native Set-0 path (or RADV if that also refuses). */
    const int p3_on = nvmtl_vk_native_p3_optin_process();
    uint32_t n_private_bufs = 0u;
    uint32_t n_private_tex = 0u;
    int cb_uses_p3 = 0;
    int use_air = 0;
    nvmtl_vk_air_plan *air_plans = NULL;
    int32_t map[NVMTL_DRV_NATIVE_MAX_BUFS];
    for (uint32_t i = 0; i < NVMTL_DRV_NATIVE_MAX_BUFS; i++) map[i] = -1;
    int32_t tex_map[NVMTL_DRV_NATIVE_MAX_TEX];
    for (uint32_t i = 0; i < NVMTL_DRV_NATIVE_MAX_TEX; i++) tex_map[i] = -1;
    int32_t ind_map[NVMTL_DRV_NATIVE_MAX_DISPS];
    for (uint32_t i = 0; i < NVMTL_DRV_NATIVE_MAX_DISPS; i++) ind_map[i] = -1;
    nvmtl_native_async_buffer abufs[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    void *native_bufs[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_native_bufs = 0;
    nvmtl_drv_tex_stage tex_stages[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_tex_stages = 0;
    uint32_t n_used = 0;
    memset(abufs, 0, sizeof abufs);
    memset(tex_stages, 0, sizeof tex_stages);

    if (nvmtl_air_nir_enabled() && nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE")) == 32) {
        air_plans = (nvmtl_vk_air_plan *)calloc(rec->n_disp, sizeof *air_plans);
        if (air_plans) {
            int ok = 1;
            for (uint32_t i = 0; i < rec->n_disp && ok; i++) {
                nvk_pipeline *p = (nvk_pipeline *)rec->disp[i].pipeline;
                if (!p || !p->native_eligible) { ok = 0; break; }
                /* P1: an indirect dispatch has no CPU grid (grid[] is zero) and the AIR layout path is direct
                 * only; abandon the AIR plan so it falls through to the Native Set-0/BDA path below. */
                if (rec->disp[i].indirect) { ok = 0; break; }
                if (nvmtl_vk_native_air_plan_build(p, &rec->disp[i], rec, &air_plans[i]) != 0) { ok = 0; break; }
                if (nvmtl_vk_native_air_ensure_isa(air_plans[i].av) != 0) { ok = 0; break; }
                for (uint32_t k = 0; k < air_plans[i].air.n_buffers; k++) {
                    const uint32_t mb = air_plans[i].metal_binding[k];
                    if (mb >= NVMTL_DRV_NATIVE_MAX_BUFS || !rec->buf[mb].bound || !rec->buf[mb].host) {
                        ok = 0;
                        break;
                    }
                    if (map[mb] < 0) {
                        if (n_used >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) { ok = 0; break; }
                        const nvmtl_drv_native_buffer *rb = &rec->buf[mb];
                        if (rb->is_private) {
                            nvmtl_native_p3_reject pre_rej = NVMTL_NATIVE_P3_REJECT_NONE;
                            const int coh_ok = rb->native_buf ? nvmtl_vk_native_buf_is_coherent(rb->native_buf) : 0;
                            if (!nvmtl_native_p3_check_private_buf(p3_on, (uint64_t)rb->size, 0ull,
                                                                   rb->native_va, rb->native_handle,
                                                                   rb->native_host, coh_ok, &pre_rej)) {
                                ok = 0;
                                break;
                            }
                            n_private_bufs++;
                            cb_uses_p3 = 1;
                        }
                        map[mb] = (int32_t)n_used;
                        nvmtl_native_async_buffer *ab = &abufs[n_used++];
                        ab->size = rb->size;
                        ab->vmid_a = rb->vmid_a;
                        if (rb->native_buf && rb->native_host && rb->native_va && rb->native_handle) {
                            int seen = 0;
                            for (uint32_t q = 0; q < n_native_bufs; q++)
                                if (native_bufs[q] == rb->native_buf) { seen = 1; break; }
                            if (!seen) {
                                if (n_native_bufs >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) { ok = 0; break; }
                                native_bufs[n_native_bufs++] = rb->native_buf;
                            }
                            ab->host = rb->native_host;
                            ab->is_native_backed = 1;
                            ab->native_va = rb->native_va;
                            ab->native_handle = rb->native_handle;
                            ab->input = 0;
                            ab->output = 0;
                        } else {
                            ab->host = rb->host;
                            ab->input = 1;
                            ab->output = 1;
                        }
                    }
                    air_plans[i].air.buffer_index[k] = (uint32_t)map[mb];
                }
            }
            if (ok) {
                /* Phase 10: stage every AIR-referenced 2D texture into a 256B-pitch-aligned host buffer backed
                 * by a VMID B BO. Write/read-write slots drain back to the RADV image on retirement. */
                uint32_t air_read_mask = 0u, air_write_mask = 0u;
                for (uint32_t i = 0; i < rec->n_disp; i++) {
                    const nvmtl_vk_air_plan *pl = &air_plans[i];
                    if (!pl->air.has_textures) continue;
                    for (uint32_t k = 0; k < pl->air.n_tex_slots; k++) {
                        const nvmtl_native_async_air_tex_slot *ts = &pl->air.tex_slots[k];
                        if (ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D &&
                            ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) continue;
                        const uint32_t bit = 1u << ts->metal_index;
                        air_read_mask |= bit;
                        if (ts->access_write) air_write_mask |= bit;
                    }
                }
                const uint32_t all_air_tex = air_read_mask | air_write_mask;
                for (uint32_t t = 0; t < NVMTL_DRV_NATIVE_MAX_TEX && ok; t++) {
                    if (!((all_air_tex >> t) & 1u)) continue;
                    const nvmtl_drv_native_texture *rt = &rec->tex[t];
                    if (!rt->bound || !rt->vk_image || !rt->vk_queue || !rt->metal_tex ||
                        !rt->width || !rt->row_pitch_bytes || !rt->height) {
                        ok = 0;
                        break;
                    }
                    const uint32_t layers = rt->array_len ? rt->array_len : 1u;
                    if (layers > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) { ok = 0; break; }
                    const uint64_t slice64 = (uint64_t)rt->row_pitch_bytes * (uint64_t)rt->height;
                    if (!slice64 || slice64 > SIZE_MAX / layers) { ok = 0; break; }
                    const size_t slice_bytes = (size_t)slice64;
                    const size_t tbytes = slice_bytes * (size_t)layers;
                    if (n_used >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS ||
                        n_tex_stages >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                        ok = 0;
                        break;
                    }
                    void *hbuf = calloc(1, tbytes);
                    if (!hbuf) { ok = 0; break; }
                    int rd = 0;
                    if (rt->array_len != 0u) {
                        for (uint32_t l = 0; l < layers; l++) {
                            rd = nvmtl_vk_image_read_region_level_layer(
                                (nvk_queue *)rt->vk_queue, (nvk_image *)rt->vk_image,
                                (uint8_t *)hbuf + (size_t)l * slice_bytes,
                                (size_t)rt->row_pitch_bytes, 0, 0, rt->width, rt->height, 0, l);
                            if (rd != 0) break;
                        }
                    } else {
                        rd = nvmtl_vk_image_read((nvk_queue *)rt->vk_queue, (nvk_image *)rt->vk_image,
                                                 hbuf, (size_t)rt->row_pitch_bytes);
                    }
                    if (rd != 0) {
                        free(hbuf);
                        ok = 0;
                        break;
                    }
                    const int is_write = ((air_write_mask >> t) & 1u) != 0u;
                    tex_map[t] = (int32_t)n_used;
                    nvmtl_native_async_buffer *ab = &abufs[n_used++];
                    memset(ab, 0, sizeof *ab);
                    ab->host = hbuf;
                    ab->size = tbytes;
                    ab->input = 1;
                    ab->output = is_write ? 1 : 0;

                    nvmtl_drv_tex_stage *ts = &tex_stages[n_tex_stages++];
                    ts->host = hbuf;
                    ts->vk_image = rt->vk_image;
                    ts->vk_queue = rt->vk_queue;
                    ts->metal_tex = (void *)CFRetain((CFTypeRef)rt->metal_tex);
                    ts->row_pitch_bytes = rt->row_pitch_bytes;
                    ts->array_len = rt->array_len;
                    ts->slice_bytes = slice_bytes;
                    ts->writeback = is_write;
                }
                if (ok) {
                    for (uint32_t i = 0; i < rec->n_disp && ok; i++) {
                        nvmtl_vk_air_plan *pl = &air_plans[i];
                        for (uint32_t k = 0; k < pl->air.n_tex_slots; k++) {
                            nvmtl_native_async_air_tex_slot *ts = &pl->air.tex_slots[k];
                            if (ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D &&
                                ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) continue;
                            const uint32_t mi = ts->metal_index;
                            if (mi >= NVMTL_DRV_NATIVE_MAX_TEX || tex_map[mi] < 0) { ok = 0; break; }
                            ts->buffer_index = (uint32_t)tex_map[mi];
                        }
                    }
                }
            }
            if (ok) {
                use_air = 1;
            } else {
                for (uint32_t q = 0; q < n_tex_stages; q++) {
                    free(tex_stages[q].host);
                    if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
                }
                n_tex_stages = 0;
                for (uint32_t t = 0; t < NVMTL_DRV_NATIVE_MAX_TEX; t++) tex_map[t] = -1;
                free(air_plans);
                air_plans = NULL;
                for (uint32_t i = 0; i < NVMTL_DRV_NATIVE_MAX_BUFS; i++) map[i] = -1;
                n_native_bufs = 0;
                n_private_bufs = 0u;
                n_private_tex = 0u;
                cb_uses_p3 = 0;
                n_used = 0;
                memset(abufs, 0, sizeof abufs);
            }
        }
    }

    nvmtl_native_var *dvars[NVMTL_DRV_NATIVE_MAX_DISPS];
    memset(dvars, 0, sizeof dvars);
    if (!use_air) {
        /* Phase 12 / P3 (Item 197): arrayed Set-0 images are admitted on the SPIR-V Set-0 path ONLY under
         * explicit P3 opt-in (NVMTL_COMPUTE_P3=1 + NVMTL_COMPUTE_BACKEND=native + Wave32 interlock). When P3
         * is off, arrayed Set-0 images stay strictly fail-closed to RADV (preserving P0/P1/P2 behavior). */
        if (!p3_on) {
            for (uint32_t i = 0; i < rec->n_disp; i++) {
                const nvk_pipeline *p = (const nvk_pipeline *)rec->disp[i].pipeline;
                if (p && (p->native_set0_tex_array_mask | p->native_set0_stex_array_mask)) {
                    pthread_mutex_unlock(&g_native_drv_lock);
                    nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_TEXTURE);
                    return -1;
                }
            }
        }
        /* Lazily compile and register each dispatch's (pipeline, threadgroup shape) native Set-0 Wave32 ISA
         * variant into the VMID B arena. A refusal submits nothing and leaves the RADV recording untouched. */
        for (uint32_t i = 0; i < rec->n_disp; i++) {
            nvk_pipeline *p = (nvk_pipeline *)rec->disp[i].pipeline;
            const nvmtl_native_fallback p_fail = (p && p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED)
                ? NVMTL_NATIVE_FALLBACK_TEXTURE : NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
            if (!p || !p->native_eligible || !p->native_spv || !p->native_spv_len) {
                pthread_mutex_unlock(&g_native_drv_lock);
                nvmtl_native_drv_count_fallback(p_fail);
                return -1;
            }
            if (nvmtl_vk_native_compile_var(p, rec->disp[i].tg) != 0) {
                pthread_mutex_unlock(&g_native_drv_lock);
                nvmtl_native_drv_count_fallback(p_fail);
                return -1;
            }
            nvmtl_native_var *v = nvmtl_vk_native_find_var(p, rec->disp[i].tg);
            if (!v || !v->ready || !v->isa || !v->isa_dwords || !v->isa_gpu_va) {
                pthread_mutex_unlock(&g_native_drv_lock);
                nvmtl_native_drv_count_fallback(p_fail);
                return -1;
            }
            dvars[i] = v;
        }

        /* Compact the bound Metal buffer indices the dispatches actually reference. A buffer with a persistent
         * VMID B BO is bound zero-copy (is_native_backed = 1); everything else keeps the staged host <-> VMID B
         * copies. For P2 SET0_MIXED pipelines, also stage each referenced 2D texture into a 256B-row-aligned
         * linear host buffer backed by VMID B. */
        nvmtl_native_fallback fail_why = NVMTL_NATIVE_OK;
        uint32_t tex_read_mask = 0u, tex_write_mask = 0u;
        for (uint32_t i = 0; i < rec->n_disp && fail_why == NVMTL_NATIVE_OK; i++) {
            nvk_pipeline *p = (nvk_pipeline *)rec->disp[i].pipeline;
            const int is_mixed = (p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED);
            const uint32_t bmask = is_mixed
                ? p->native_set0_buf_mask
                : (p->native_set0_bindings >= 32u ? 0xFFFFFFFFu : ((1u << p->native_set0_bindings) - 1u));
            for (uint32_t b = 0; b < NVMTL_DRV_NATIVE_MAX_BUFS; b++) {
                if (!((bmask >> b) & 1u)) continue;
                if (!rec->buf[b].bound || !rec->buf[b].host) {
                    fail_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                    break;
                }
                if (map[b] < 0) {
                    if (n_used >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                        fail_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                        break;
                    }
                    map[b] = (int32_t)n_used;
                    nvmtl_native_async_buffer *ab = &abufs[n_used++];
                    const nvmtl_drv_native_buffer *rb = &rec->buf[b];
                    if (rb->is_private) {
                        nvmtl_native_p3_reject pre_rej = NVMTL_NATIVE_P3_REJECT_NONE;
                        const int coh_ok = rb->native_buf ? nvmtl_vk_native_buf_is_coherent(rb->native_buf) : 0;
                        if (!nvmtl_native_p3_check_private_buf(p3_on, (uint64_t)rb->size, 0ull,
                                                               rb->native_va, rb->native_handle,
                                                               rb->native_host, coh_ok, &pre_rej)) {
                            if (p3_on) nvmtl_native_p3_live_stats_note_reject(pre_rej);
                            fail_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                            break;
                        }
                        n_private_bufs++;
                        cb_uses_p3 = 1;
                    }
                    ab->size = rb->size;
                    ab->vmid_a = rb->vmid_a;
                    if (rb->native_buf && rb->native_host && rb->native_va && rb->native_handle) {
                        int seen = 0;
                        for (uint32_t q = 0; q < n_native_bufs; q++)
                            if (native_bufs[q] == rb->native_buf) { seen = 1; break; }
                        if (!seen) {
                            if (n_native_bufs >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                                fail_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                                break;
                            }
                            native_bufs[n_native_bufs++] = rb->native_buf;
                        }
                        ab->host = rb->native_host;
                        ab->is_native_backed = 1;
                        ab->native_va = rb->native_va;
                        ab->native_handle = rb->native_handle;
                        ab->input = 0;
                        ab->output = 0;
                    } else {
                        ab->host = rb->host;
                        ab->input = 1;
                        ab->output = 1;
                    }
                }
            }
            if (is_mixed && fail_why == NVMTL_NATIVE_OK) {
                tex_read_mask |= p->native_set0_tex_mask | p->native_set0_stex_mask;
                tex_write_mask |= p->native_set0_stex_mask;
            }
        }
        /* Stage any referenced P2 2D linear textures into 256B-pitch-aligned host buffers. */
        const uint32_t all_tex_mask = tex_read_mask | tex_write_mask;
        for (uint32_t t = 0; t < NVMTL_DRV_NATIVE_MAX_TEX && fail_why == NVMTL_NATIVE_OK; t++) {
            if (!((all_tex_mask >> t) & 1u)) continue;
            const nvmtl_drv_native_texture *rt = &rec->tex[t];
            if (!rt->bound || !rt->vk_image || !rt->vk_queue || !rt->metal_tex ||
                !rt->row_pitch_bytes || !rt->height) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            /* Phase 12 / P3: plain 2D on P2; 2D-Array & Private textures admitted ONLY under P3 opt-in. */
            if (rt->array_len != 0u && !p3_on) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            if (rt->is_private && !p3_on) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            const uint32_t layers = rt->array_len ? rt->array_len : 1u;
            if (layers > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            const uint64_t slice64 = (uint64_t)rt->row_pitch_bytes * (uint64_t)rt->height;
            if (!slice64 || slice64 > SIZE_MAX / layers || slice64 * (uint64_t)layers > NVMTL_NATIVE_BUF_MAX_BYTES) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            const size_t slice_bytes = (size_t)slice64;
            const size_t tbytes = slice_bytes * (size_t)layers;
            if (n_used >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS || n_tex_stages >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            void *hbuf = calloc(1, tbytes);
            if (!hbuf) {
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            int rd = 0;
            if (rt->array_len != 0u) {
                for (uint32_t l = 0; l < layers; l++) {
                    rd = nvmtl_vk_image_read_region_level_layer(
                        (nvk_queue *)rt->vk_queue, (nvk_image *)rt->vk_image,
                        (uint8_t *)hbuf + (size_t)l * slice_bytes,
                        (size_t)rt->row_pitch_bytes, 0, 0, rt->width, rt->height, 0, l);
                    if (rd != 0) break;
                }
            } else {
                rd = nvmtl_vk_image_read((nvk_queue *)rt->vk_queue, (nvk_image *)rt->vk_image,
                                         hbuf, (size_t)rt->row_pitch_bytes);
            }
            if (rd != 0) {
                free(hbuf);
                fail_why = NVMTL_NATIVE_FALLBACK_TEXTURE;
                break;
            }
            const int is_write = ((tex_write_mask >> t) & 1u) != 0u;
            if (rt->is_private) { n_private_tex++; cb_uses_p3 = 1; }
            if (rt->array_len != 0u) cb_uses_p3 = 1;
            tex_map[t] = (int32_t)n_used;
            nvmtl_native_async_buffer *ab = &abufs[n_used++];
            memset(ab, 0, sizeof *ab);
            ab->host = hbuf;
            ab->size = tbytes;
            ab->input = 1;
            ab->output = is_write ? 1 : 0;

            nvmtl_drv_tex_stage *ts = &tex_stages[n_tex_stages++];
            ts->host = hbuf;
            ts->vk_image = rt->vk_image;
            ts->vk_queue = rt->vk_queue;
            ts->metal_tex = (void *)CFRetain((CFTypeRef)rt->metal_tex);
            ts->row_pitch_bytes = rt->row_pitch_bytes;
            ts->array_len = rt->array_len;
            ts->slice_bytes = slice_bytes;
            ts->writeback = is_write;
        }
        if (fail_why != NVMTL_NATIVE_OK) {
            for (uint32_t q = 0; q < n_tex_stages; q++) {
                free(tex_stages[q].host);
                if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
            }
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_native_drv_count_fallback(fail_why);
            return -1;
        }
    } else {
        static int said_air;
        if (!said_air++) nvlog("native backend: AIR ISA commit path active (NVMTL_COMPUTE_WAVE_SIZE=32)");
    }

    /* P1: every indirect dispatch binds its args MTLBuffer as one more zero-copy VMID B buffer (deduplicated
     * when a bound shader buffer already names the exact same slice). Its RADV address is registered as poison
     * like any other binding, and its VMID B BO gets one coherence reference until retirement. The AIR plan
     * path above rejects indirect dispatches (see the attempt loop), so this runs only for the Native Set-0 /
     * BDA path. */
    {
        nvmtl_native_fallback ind_why = NVMTL_NATIVE_OK;
        for (uint32_t i = 0; i < rec->n_disp && ind_why == NVMTL_NATIVE_OK; i++) {
            if (!rec->disp[i].indirect) continue;
            const nvmtl_drv_native_dispatch *rd = &rec->disp[i];
            if (!rd->indirect_native_buf || !rd->indirect_native_host || !rd->indirect_va ||
                !rd->indirect_handle || !rd->indirect_size) {
                ind_why = NVMTL_NATIVE_FALLBACK_INDIRECT;
                break;
            }
            int32_t found = -1;
            for (uint32_t k = 0; k < n_used; k++) {
                if (abufs[k].is_native_backed && abufs[k].native_va == rd->indirect_va &&
                    abufs[k].native_handle == rd->indirect_handle && abufs[k].size == (size_t)rd->indirect_size) {
                    found = (int32_t)k;
                    break;
                }
            }
            if (found < 0) {
                if (n_used >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                    ind_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                    break;
                }
                nvmtl_native_async_buffer *ab = &abufs[n_used];
                memset(ab, 0, sizeof *ab);
                ab->host = rd->indirect_native_host;
                ab->size = (size_t)rd->indirect_size;
                ab->vmid_a = rd->indirect_vmid_a;
                ab->is_native_backed = 1;
                ab->native_va = rd->indirect_va;
                ab->native_handle = rd->indirect_handle;
                ab->input = 0;
                ab->output = 0;
                found = (int32_t)n_used++;
            }
            int seen = 0;
            for (uint32_t k = 0; k < n_native_bufs; k++)
                if (native_bufs[k] == rd->indirect_native_buf) { seen = 1; break; }
            if (!seen) {
                if (n_native_bufs >= NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
                    ind_why = NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
                    break;
                }
                native_bufs[n_native_bufs++] = rd->indirect_native_buf;
            }
            ind_map[i] = found;
        }
        if (ind_why != NVMTL_NATIVE_OK) {
            for (uint32_t q = 0; q < n_tex_stages; q++) {
                free(tex_stages[q].host);
                if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
            }
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_native_drv_count_fallback(ind_why);
            return -1;
        }
    }

    nvmtl_native_async_dispatch ads_stack[8];
    nvmtl_native_async_dispatch *ads = ads_stack;
    int ads_heap = 0;
    if (rec->n_disp > 8) {
        ads = (nvmtl_native_async_dispatch *)calloc(rec->n_disp, sizeof *ads);
        if (!ads) {
            for (uint32_t q = 0; q < n_tex_stages; q++) {
                free(tex_stages[q].host);
                if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
            }
            free(air_plans);
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
            return -1;
        }
        ads_heap = 1;
    }
    memset(ads, 0, (size_t)rec->n_disp * sizeof *ads);
    int built = 1;
    if (use_air) {
        for (uint32_t i = 0; i < rec->n_disp && built; i++) {
            nvmtl_vk_air_plan *pl = &air_plans[i];
            const nvmtl_air_nir_compiled *c = (const nvmtl_air_nir_compiled *)pl->av->compiled;
            nvmtl_native_async_dispatch *ad = &ads[i];
            if (!c || !c->isa || !c->isa_bytes || (c->isa_bytes & 3u) || !pl->av->isa_gpu_va) {
                built = 0;
                break;
            }
            ad->d.isa = (const uint32_t *)(const void *)c->isa;
            ad->d.isa_dwords = (uint32_t)(c->isa_bytes / 4u);
            ad->d.isa_gpu_va = pl->av->isa_gpu_va;
            ad->d.rsrc1 = c->rsrc1;
            ad->d.rsrc2 = c->rsrc2;
            ad->d.rsrc3 = c->rsrc3;
            ad->d.resource_limits = 0;
            ad->d.wave_size = 32;
            for (int k = 0; k < 3; k++) {
                ad->d.grid[k] = rec->disp[i].grid[k];
                ad->d.tg_size[k] = rec->disp[i].tg[k];
            }
            ad->air = 1;
            ad->air_layout = pl->air;
            ad->need_barrier = rec->disp[i].need_barrier;
            ad->same_pipeline = rec->disp[i].same_pipeline;
            if (p3_on && pl->air.has_textures) {
                for (uint32_t k = 0; k < pl->air.n_tex_slots && k < NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS; k++) {
                    const nvmtl_native_async_air_tex_slot *ts = &pl->air.tex_slots[k];
                    if ((ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D ||
                         ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) &&
                        ts->access_write != 0u) {
                        const uint32_t mi = ts->metal_index;
                        if (mi >= NVMTL_DRV_NATIVE_MAX_TEX || !rec->tex[mi].writable) {
                            nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY);
                            built = 0;
                            break;
                        }
                        ad->p3_uav_store = 1;
                        ad->p3_uav_trailing_flush = 1;
                        cb_uses_p3 = 1;
                    }
                }
            }
            if (rec->disp[i].p2_lds_enable) {
                ad->p2_lds_enable = 1;
                ad->p2_static_lds_bytes = c->lds_bytes;
                ad->p2_lds_state = rec->disp[i].p2_lds;
                if (p3_on) cb_uses_p3 = 1;
            }
        }
    } else {
        for (uint32_t i = 0; i < rec->n_disp && built; i++) {
            nvk_pipeline *p = (nvk_pipeline *)rec->disp[i].pipeline;
            nvmtl_native_async_dispatch *ad = &ads[i];
            nvmtl_native_var *v = dvars[i];
            if (!v || !v->ready) { built = 0; break; }
            ad->d.isa = v->isa;
            ad->d.isa_dwords = v->isa_dwords;
            ad->d.isa_gpu_va = v->isa_gpu_va;
            ad->d.rsrc1 = v->rsrc1; ad->d.rsrc2 = v->rsrc2; ad->d.rsrc3 = v->rsrc3;
            ad->d.resource_limits = 0;
            ad->d.wave_size = 32;
            for (int k = 0; k < 3; k++) {
                ad->d.grid[k] = rec->disp[i].grid[k];
                ad->d.tg_size[k] = rec->disp[i].tg[k];
            }
            ad->set0_ptr_sgprs = v->set0_ptr_sgprs;
            if (p->native_abi_kind == (uint32_t)NVMTL_NATIVE_ABI_SET0_MIXED) {
                ad->set0_mixed = 1;
                uint32_t ne = 0u;
                for (uint32_t b = 0u; b < NVMTL_DRV_NATIVE_MAX_BUFS && built; b++) {
                    if (!((p->native_set0_buf_mask >> b) & 1u)) continue;
                    if (map[b] < 0 || ne >= NVMTL_SET0_MIXED_MAX_ENTRIES) { built = 0; break; }
                    nvmtl_native_async_set0_entry *e = &ad->set0_entries[ne++];
                    e->binding = b;
                    e->kind = NVMTL_SET0_DESC_STORAGE_BUFFER;
                    e->buffer_index = (uint32_t)map[b];
                    e->stride_bytes = 4u;
                }
                for (uint32_t t = 0u; t < NVMTL_DRV_NATIVE_MAX_TEX && built; t++) {
                    if (!((p->native_set0_tex_mask >> t) & 1u)) continue;
                    if (tex_map[t] < 0 || ne >= NVMTL_SET0_MIXED_MAX_ENTRIES) { built = 0; break; }
                    const nvmtl_drv_native_texture *rt = &rec->tex[t];
                    const int is_arr = ((p->native_set0_tex_array_mask >> t) & 1u) != 0u;
                    if (is_arr) {
                        if (!p3_on || rt->array_len == 0u) {
                            if (p3_on) nvmtl_native_p3_live_stats_note_reject(NVMTL_NATIVE_P3_REJECT_UAV_TYPE);
                            built = 0;
                            break;
                        }
                        cb_uses_p3 = 1;
                    } else if (rt->array_len != 0u) {
                        built = 0;
                        break;
                    }
                    nvmtl_native_async_set0_entry *e = &ad->set0_entries[ne++];
                    e->binding = NVMTL_ABI_TEX_BINDING_BASE + t;
                    e->kind = is_arr ? NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY : NVMTL_SET0_DESC_SAMPLED_IMAGE;
                    e->buffer_index = (uint32_t)tex_map[t];
                    e->tex_format = rt->format;
                    e->tex_width = rt->width;
                    e->tex_height = rt->height;
                    e->tex_array_len = is_arr ? rt->array_len : 0u;
                    e->tex_row_pitch = rt->row_pitch_bytes;
                }
                for (uint32_t s = 0u; s < NVMTL_DRV_NATIVE_MAX_SAMPS && built; s++) {
                    if (!((p->native_set0_samp_mask >> s) & 1u)) continue;
                    if (!rec->samp[s].bound || ne >= NVMTL_SET0_MIXED_MAX_ENTRIES) { built = 0; break; }
                    nvmtl_native_async_set0_entry *e = &ad->set0_entries[ne++];
                    e->binding = NVMTL_ABI_SAMP_BINDING_BASE + s;
                    e->kind = NVMTL_SET0_DESC_SAMPLER;
                    e->buffer_index = NVMTL_NATIVE_ASYNC_UNBOUND;
                    e->sampler = rec->samp[s].desc;
                }
                for (uint32_t t = 0u; t < NVMTL_DRV_NATIVE_MAX_TEX && built; t++) {
                    if (!((p->native_set0_stex_mask >> t) & 1u)) continue;
                    if (tex_map[t] < 0 || ne >= NVMTL_SET0_MIXED_MAX_ENTRIES) { built = 0; break; }
                    const nvmtl_drv_native_texture *rt = &rec->tex[t];
                    const int is_arr = ((p->native_set0_stex_array_mask >> t) & 1u) != 0u;
                    nvmtl_native_p3_reject uav_rej = NVMTL_NATIVE_P3_REJECT_NONE;
                    nvmtl_native_async_set0_entry *e = &ad->set0_entries[ne++];
                    if (!nvmtl_native_p3_populate_uav_entry(e, ad,
                                                            NVMTL_ABI_STEX_BINDING_NUMBER + t,
                                                            (uint32_t)tex_map[t],
                                                            rt->format, rt->width, rt->height,
                                                            rt->array_len, rt->row_pitch_bytes,
                                                            is_arr, rt->writable, p3_on, &uav_rej)) {
                        if (p3_on) nvmtl_native_p3_live_stats_note_reject(uav_rej);
                        built = 0;
                        break;
                    }
                    if (p3_on) cb_uses_p3 = 1;
                }
                ad->n_set0_entries = ne;
                if (ne == 0u) built = 0;
            } else {
                ad->n_set0_bindings = p->native_set0_bindings;
                for (uint32_t b = 0; b < p->native_set0_bindings && b < NVMTL_PM4_SET0_MAX_BINDINGS; b++) {
                    ad->set0_buffer_index[b] = (uint32_t)map[b];
                    ad->set0_stride_bytes[b] = 4u;
                }
            }
            uint32_t block[12];
            if (rec->disp[i].indirect) {
                /* P1: the grid is GPU-only; the record-time mask check guarantees the shader reads only the zero
                 * thread_base/group_base members. Every grid-derived member stays zero. */
                if (p->native_pc_mask & ~NVMTL_DRV_NATIVE_PC_INDIRECT_MASK) { built = 0; break; }
                if (ind_map[i] < 0) { built = 0; break; }
                ad->indirect = 1;
                ad->indirect_buffer_index = (uint32_t)ind_map[i];
                ad->indirect_offset = rec->disp[i].indirect_offset;
                for (int k = 0; k < 3; k++) ad->d.grid[k] = 0;
                memset(block, 0, sizeof block);
            } else {
                for (int k = 0; k < 3; k++) block[k] = rec->disp[i].grid[k] * rec->disp[i].tg[k];
                block[3] = block[4] = block[5] = 0;
                block[6] = block[7] = block[8] = 0;
                block[9] = rec->disp[i].grid[0]; block[10] = rec->disp[i].grid[1]; block[11] = rec->disp[i].grid[2];
            }
            uint32_t nsc = 0;
            /* Pack exactly the inline push-constant members RADV placed in user data for this variant, in
             * ascending member order (the compiled inline_push_constant_mask). The pipeline's static
             * native_pc_mask can be a superset when a multi-lane builtin lane is dead. */
            for (uint32_t m = 0; m < 32u; m++) {
                if (!((v->pc_mask >> m) & 1u)) continue;
                if (m >= 12u || nsc >= NVMTL_PM4_MAX_USER_DATA) { built = 0; break; }
                ad->scalars[nsc++] = block[m];
            }
            if (nsc != v->pc_count) built = 0;
            if (v->cs_state_sgprs == 1u) {
                if (v->cs_state_user_sgpr != v->set0_ptr_sgprs + nsc ||
                    nsc >= NVMTL_PM4_MAX_USER_DATA - v->set0_ptr_sgprs) {
                    built = 0;
                } else {
                    /* RADV AC_UD_CS_STATE: CS_STATE_IS_COMPUTE_QUEUE (bit 0) = 1 on IP_COMPUTE so any custom
                     * border color bit is cleared safely on the compute queue (radv_cmd_buffer.c:3236). */
                    ad->scalars[nsc++] = NVMTL_RADV_CS_STATE_IS_COMPUTE_QUEUE_BIT;
                }
            } else if (v->cs_state_sgprs != 0u) {
                built = 0;
            }
            ad->n_scalars = nsc;
            ad->need_barrier = rec->disp[i].need_barrier;
            ad->same_pipeline = rec->disp[i].same_pipeline;
            if (rec->disp[i].p2_lds_enable) {
                ad->p2_lds_enable = 1;
                ad->p2_static_lds_bytes = v->lds_bytes;
                ad->p2_lds_state = rec->disp[i].p2_lds;
                if (p3_on) cb_uses_p3 = 1;
            }
            if (p3_on && rec->disp[i].indirect) cb_uses_p3 = 1;
        }
    }
    if (!built) {
        for (uint32_t q = 0; q < n_tex_stages; q++) {
            free(tex_stages[q].host);
            if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
        }
        if (ads_heap) free(ads);
        free(air_plans);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_native_drv_count_fallback(n_tex_stages ? NVMTL_NATIVE_FALLBACK_TEXTURE
                                                     : NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = abufs;
    desc.n_buffers = n_used;
    desc.dispatches = ads;
    desc.n_dispatches = rec->n_disp;

    /* Resolve the optional event hooks to the driver's nvmtl_native_event objects. */
    nvmtl_drv_event_slot *wait_slot = NULL, *sig_slot = NULL;
    if (rec->has_wait && !rec->wait_satisfied) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        wait_slot = nvmtl_drv_event_slot_locked(rec->wait_event, 0);
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!wait_slot) {
            for (uint32_t q = 0; q < n_tex_stages; q++) {
                free(tex_stages[q].host);
                if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
            }
            if (ads_heap) free(ads);
            free(air_plans);
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        desc.wait_event = &wait_slot->ev;
        desc.wait_value = rec->wait_value;
    }
    if (rec->has_signal) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        sig_slot = nvmtl_drv_event_slot_locked(rec->signal_event, 1);
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!sig_slot) {
            for (uint32_t q = 0; q < n_tex_stages; q++) {
                free(tex_stages[q].host);
                if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
            }
            if (ads_heap) free(ads);
            free(air_plans);
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        desc.signal_event = &sig_slot->ev;
        desc.signal_value = rec->signal_value;
    }

    nvmtl_drv_done_ctx *ctx = nvmtl_drv_done_ctx_alloc();
    if (!ctx) {
        for (uint32_t q = 0; q < n_tex_stages; q++) {
            free(tex_stages[q].host);
            if (tex_stages[q].metal_tex) CFRelease(tex_stages[q].metal_tex);
        }
        if (ads_heap) free(ads);
        free(air_plans);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return -1;
    }
    ctx->fn = on_complete;
    ctx->user = user;
    if (sig_slot) {
        /* Retain the app's event for the lifetime of this in-flight submission. The app may release its last
         * reference the moment commit returns; the trampoline still has to signal it after retirement. */
        ctx->signal_metal = (void *)CFRetain((CFTypeRef)rec->signal_event);
        ctx->signal_value = rec->signal_value;
    }
    /* Zero-copy buffers: drain any RADV user, copy VMID A -> B when needed and hold one native reference per
     * unique buffer until the retirement trampoline releases it. The runtime then copies nothing. */
    for (uint32_t k = 0; k < n_native_bufs; k++) nvmtl_vk_native_buf_acquire(native_bufs[k]);
    ctx->n_native_bufs = n_native_bufs;
    for (uint32_t k = 0; k < n_native_bufs; k++) ctx->native_bufs[k] = native_bufs[k];
    ctx->n_tex_stages = n_tex_stages;
    for (uint32_t k = 0; k < n_tex_stages; k++) ctx->tex_stages[k] = tex_stages[k];
    desc.on_complete = nvmtl_drv_done_trampoline;
    desc.user = ctx;

    uint64_t seqno = 0;
    nvmtl_native_p3_reject p3_rej = NVMTL_NATIVE_P3_REJECT_NONE;
    nvmtl_native_p3_submit_summary p3_sum;
    memset(&p3_sum, 0, sizeof p3_sum);
    const int route_p3 = (p3_on && cb_uses_p3) ? 1 : 0;
    const nvmtl_pm4_status st = route_p3
        ? nvmtl_native_p3_async_submit(g_native_async, &desc, n_private_bufs, &p3_rej, &p3_sum, &seqno)
        : nvmtl_native_async_submit(g_native_async, &desc, &seqno);
    if (st != NVMTL_PM4_OK) {
        nvmtl_native_async_stats after;
        nvmtl_native_async_stats_get(g_native_async, &after);
        for (uint32_t k = 0; k < n_native_bufs; k++) nvmtl_vk_native_buf_release(native_bufs[k], 0);
        ctx->n_native_bufs = 0;
        for (uint32_t k = 0; k < ctx->n_tex_stages; k++) {
            free(ctx->tex_stages[k].host);
            if (ctx->tex_stages[k].metal_tex) CFRelease(ctx->tex_stages[k].metal_tex);
        }
        ctx->n_tex_stages = 0;
        if (ctx->signal_metal) CFRelease(ctx->signal_metal);
        if (ctx->heap) free(ctx);
        else if (ctx->pool_idx >= 0) __atomic_store_n(&g_native_done_used[ctx->pool_idx], 0, __ATOMIC_RELEASE);
        if (ads_heap) free(ads);
        free(air_plans);
        pthread_mutex_unlock(&g_native_drv_lock);
        const int leak = after.vmid_refusals > g_native_vmid_refusals_seen;
        g_native_vmid_refusals_seen = after.vmid_refusals;
        if (leak)
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_VMID_LEAK);
        else if (st == NVMTL_PM4_ERR_LDS)
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
        else if (st == NVMTL_PM4_ERR_TRANSPORT)
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        else if (n_tex_stages)
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_TEXTURE);
        else
            nvmtl_native_drv_count_fallback(NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return -1;
    }
    if (sig_slot && rec->signal_value > sig_slot->promised) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        if (rec->signal_value > sig_slot->promised) sig_slot->promised = rec->signal_value;
        pthread_mutex_unlock(&g_native_drv_events_lock);
    }
    if (use_air) nvmtl_air_nir_note_dispatch(rec->n_disp);
    if (route_p3) {
        nvmtl_native_compute_stats_note_p3(&g_compute_backend_stats,
                                           p3_sum.p3_dispatches,
                                           n_private_bufs,
                                           p3_sum.uav_2d_array_dispatches,
                                           p3_sum.trailing_flushes);
        if (n_private_tex) nvmtl_native_p3_live_stats_note_private_tex(n_private_tex);
    }
    for (uint32_t i = 0; i < rec->n_disp; i++) {
        nvmtl_compute_backend_stats_note(&g_compute_backend_stats, NVMTL_NATIVE_OK);
        if (rec->disp[i].indirect)
            nvmtl_native_compute_stats_note_indirect(&g_compute_backend_stats, 1);
        if ((!use_air && ads[i].set0_mixed) ||
            (use_air && ads[i].air && ads[i].air_layout.has_textures))
            nvmtl_native_compute_stats_note_textures(&g_compute_backend_stats, 1);
    }
    if (ads_heap) free(ads);
    free(air_plans);
    pthread_mutex_unlock(&g_native_drv_lock);
    return 0;
}

/* ---- P3B: independent opt-in native MEC CP-DMA blit runtime --------------------------------------------------- */

static const char *nvmtl_vk_blit_op_kind_name(nvmtl_drv_blit_kind k)
{
    switch (k) {
    case NVMTL_DRV_BLIT_COPY_BUF:   return "copy_buf";
    case NVMTL_DRV_BLIT_FILL_BUF:   return "fill_buf";
    case NVMTL_DRV_BLIT_BUF_TO_TEX: return "buf_to_tex";
    case NVMTL_DRV_BLIT_TEX_TO_BUF: return "tex_to_buf";
    case NVMTL_DRV_BLIT_TEX_TO_TEX: return "tex_to_tex";
    default:                        return "unknown";
    }
}

static int nvmtl_vk_nb_is_g2_surface(const void *p)
{
    const nvmtl_native_buf *nb = (const nvmtl_native_buf *)p;
    return (nb && nb->is_g2_surface) ? 1 : 0;
}

/* Wave 18C (Item 273): bounded per-blit fallback diagnostic under NVMTL_RENDER_G2_LOG=1. Names the
 * fallback reason, the first blit op kind, and whether src/dst backings are G2 surface planes. */
static void nvmtl_vk_blit_fallback_log(const char *site, nvmtl_blit_fallback_reason why,
                                       const nvmtl_drv_blit_rec *rec, int src_g2, int dst_g2)
{
    if (!nvmtl_g2_runtime_log_enabled()) return;
    static _Atomic uint32_t logged;
    const uint32_t n = atomic_fetch_add(&logged, 1u) + 1u;
    if (n > 32u && (n & 63u) != 0u) return;
    const int n_ops = rec ? (int)rec->n_ops : 0;
    const char *op = (rec && rec->n_ops > 0u) ? nvmtl_vk_blit_op_kind_name(rec->ops[0].kind) : "none";
    char line[352];
    (void)snprintf(line, sizeof line,
                   "nvmtl-g2: blit fallback site=%s why=%s(%d) ops=%d op0=%s candidate=%d "
                   "src_g2=%d dst_g2=%d",
                   site, nvmtl_blit_fallback_reason_name(why), (int)why, n_ops, op,
                   rec ? rec->candidate : -1, src_g2, dst_g2);
    line[sizeof line - 1u] = '\0';
    nvmtl_g2_runtime_log_line(line);
}

static void nvmtl_vk_blit_fallback_log_rec(const char *site, nvmtl_blit_fallback_reason why,
                                           const nvmtl_drv_blit_rec *rec)
{
    int src_g2 = -1, dst_g2 = -1;
    if (rec && rec->n_ops > 0u) {
        src_g2 = rec->ops[0].src_native_buf ? nvmtl_vk_nb_is_g2_surface(rec->ops[0].src_native_buf) : 0;
        dst_g2 = rec->ops[0].dst_native_buf ? nvmtl_vk_nb_is_g2_surface(rec->ops[0].dst_native_buf) : 0;
    }
    nvmtl_vk_blit_fallback_log(site, why, rec, src_g2, dst_g2);
}

void nvmtl_vk_native_blit_count_fallback(nvmtl_blit_fallback_reason why)
{
    if (why == NVMTL_BLIT_FB_NONE || why >= NVMTL_BLIT_FB_REASON_COUNT)
        why = NVMTL_BLIT_FB_INELIGIBLE_OP;
    nvmtl_vk_blit_fallback_log("external", why, NULL, -1, -1);
    pthread_mutex_lock(&g_native_blit_stats_lock);
    nvmtl_native_blit_stats_note_fallback(&g_native_blit_stats, why);
    pthread_mutex_unlock(&g_native_blit_stats_lock);
}

void nvmtl_vk_native_blit_stats(NVMTLNativeBlitStats *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_native_blit_stats_lock);
    *out = g_native_blit_stats;
    pthread_mutex_unlock(&g_native_blit_stats_lock);
}

nvmtl_drv_blit_rec *nvmtl_vk_native_blit_rec_new(void)
{
    if (!nvmtl_vk_native_blit_optin_process()) return NULL;
    nvmtl_drv_blit_rec *r = (nvmtl_drv_blit_rec *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->candidate = 1;
    r->why = NVMTL_BLIT_FB_NONE;
    return r;
}

void nvmtl_vk_native_blit_rec_free(nvmtl_drv_blit_rec *rec)
{
    free(rec);
}

void nvmtl_vk_native_blit_rec_note_ineligible(nvmtl_drv_blit_rec *rec, nvmtl_blit_fallback_reason why)
{
    if (!rec || !rec->candidate) return;
    if (why == NVMTL_BLIT_FB_NONE || why >= NVMTL_BLIT_FB_REASON_COUNT)
        why = NVMTL_BLIT_FB_INELIGIBLE_OP;
    rec->candidate = 0;
    rec->why = why;
}

void nvmtl_vk_native_blit_rec_note_event(nvmtl_drv_blit_rec *rec, int is_signal, void *event, uint64_t value,
                                         int have_signaled, uint64_t signaled)
{
    if (!rec || !rec->candidate) return;
    if (!event) { nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_INELIGIBLE_OP); return; }
    pthread_mutex_lock(&g_native_drv_events_lock);
    nvmtl_drv_event_slot *slot = nvmtl_drv_event_slot_locked(event, 1);
    if (!slot) {
        pthread_mutex_unlock(&g_native_drv_events_lock);
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return;
    }
    if (have_signaled) nvmtl_native_event_signal(&slot->ev, signaled);
    if (is_signal) {
        if (rec->has_signal) rec->event_overflow = 1;
        else { rec->has_signal = 1; rec->signal_event = event; rec->signal_value = value; }
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (rec->event_overflow) nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_INELIGIBLE_OP);
        return;
    }
    const int satisfied_by_metal = have_signaled && signaled >= value;
    const int satisfied_by_native = slot->promised >= value;
    if (rec->has_wait || (!satisfied_by_metal && !satisfied_by_native)) rec->event_overflow = 1;
    else { rec->has_wait = 1; rec->wait_event = event; rec->wait_value = value; rec->wait_satisfied = satisfied_by_metal; }
    pthread_mutex_unlock(&g_native_drv_events_lock);
    if (rec->event_overflow) nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_INELIGIBLE_OP);
}

static int blit_rec_track_buf(nvmtl_drv_blit_rec *rec, void *nb, uint64_t size, uint64_t vmid_a, int written)
{
    if (!rec || !nb || !size) return 0;
    for (uint32_t i = 0; i < rec->n_bufs; i++) {
        if (rec->bufs[i].native_buf == nb) {
            if (written) rec->bufs[i].written = 1;
            return 1;
        }
    }
    if (rec->n_bufs >= NVMTL_DRV_BLIT_MAX_BUFS) return 0;
    nvmtl_drv_blit_buf_ref *ref = &rec->bufs[rec->n_bufs++];
    ref->native_buf = nb;
    ref->vmid_a = vmid_a;
    ref->size = size;
    ref->written = written ? 1 : 0;
    return 1;
}

int nvmtl_vk_native_blit_rec_add_copy_buf(nvmtl_drv_blit_rec *rec,
                                          void *src_nb, uint64_t src_base_va, uint64_t src_size,
                                          uint64_t src_vmid_a, uint64_t src_off,
                                          void *dst_nb, uint64_t dst_base_va, uint64_t dst_size,
                                          uint64_t dst_vmid_a, uint64_t dst_off,
                                          uint64_t size)
{
    if (!rec) return -1;
    if (!rec->candidate) return -1;
    if (!src_nb || !dst_nb || !src_base_va || !dst_base_va) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_MISSING_GPUVA);
        return -1;
    }
    if (src_off > src_size || size > src_size - src_off ||
        dst_off > dst_size || size > dst_size - dst_off) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_OVERLAP);
        return -1;
    }
    if (size == 0u) return 0;
    if (src_base_va > UINT64_MAX - src_off || dst_base_va > UINT64_MAX - dst_off) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_OVERLAP);
        return -1;
    }
    const uint64_t src_va = src_base_va + src_off;
    const uint64_t dst_va = dst_base_va + dst_off;
    if (nvmtl_pm4_gfx11_ranges_overlap(src_va, size, dst_va, size)) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_OVERLAP);
        return -1;
    }
    if (rec->n_ops >= NVMTL_DRV_BLIT_MAX_OPS) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    if (!blit_rec_track_buf(rec, src_nb, src_size, src_vmid_a, 0) ||
        !blit_rec_track_buf(rec, dst_nb, dst_size, dst_vmid_a, 1)) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    nvmtl_drv_blit_op *op = &rec->ops[rec->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_DRV_BLIT_COPY_BUF;
    op->src_native_buf = src_nb;
    op->src_va = src_va;
    op->src_stride = size;
    op->dst_native_buf = dst_nb;
    op->dst_va = dst_va;
    op->dst_stride = size;
    op->row_bytes = size;
    op->rows = 1u;
    op->total_bytes = size;
    op->contiguous = 1;
    return 0;
}

int nvmtl_vk_native_blit_rec_add_fill_buf(nvmtl_drv_blit_rec *rec,
                                          void *dst_nb, uint64_t dst_base_va, uint64_t dst_size,
                                          uint64_t dst_vmid_a, uint64_t dst_off,
                                          uint64_t size, uint8_t value)
{
    if (!rec) return -1;
    if (!rec->candidate) return -1;
    if (!dst_nb || !dst_base_va) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_MISSING_GPUVA);
        return -1;
    }
    if (dst_off > dst_size || size > dst_size - dst_off) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_OVERLAP);
        return -1;
    }
    if (size == 0u) return 0;
    if (dst_base_va > UINT64_MAX - dst_off) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_OVERLAP);
        return -1;
    }
    const uint64_t dst_va = dst_base_va + dst_off;
    if ((dst_va & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u ||
        (size & (NVMTL_GFX11_CPDMA_FILL_ALIGN - 1u)) != 0u) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_UNALIGNED);
        return -1;
    }
    if (rec->n_ops >= NVMTL_DRV_BLIT_MAX_OPS) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    if (!blit_rec_track_buf(rec, dst_nb, dst_size, dst_vmid_a, 1)) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    nvmtl_drv_blit_op *op = &rec->ops[rec->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = NVMTL_DRV_BLIT_FILL_BUF;
    op->dst_native_buf = dst_nb;
    op->dst_va = dst_va;
    op->dst_stride = size;
    op->row_bytes = size;
    op->rows = 1u;
    op->total_bytes = size;
    op->contiguous = 1;
    op->fill_value = value;
    return 0;
}

int nvmtl_vk_native_blit_rec_add_span2d(nvmtl_drv_blit_rec *rec, nvmtl_drv_blit_kind kind,
                                        void *src_nb, uint64_t src_buf_size, uint64_t src_vmid_a,
                                        void *dst_nb, uint64_t dst_buf_size, uint64_t dst_vmid_a,
                                        const nvmtl_blit_2d_span *span)
{
    if (!rec) return -1;
    if (!rec->candidate) return -1;
    if (!span || !src_nb || !dst_nb || !span->src_va || !span->dst_va) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_MISSING_GPUVA);
        return -1;
    }
    if (span->rows == 0u || span->row_bytes == 0u) return 0;
    if (rec->n_ops >= NVMTL_DRV_BLIT_MAX_OPS) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    if (!blit_rec_track_buf(rec, src_nb, src_buf_size, src_vmid_a, 0) ||
        !blit_rec_track_buf(rec, dst_nb, dst_buf_size, dst_vmid_a, 1)) {
        nvmtl_vk_native_blit_rec_note_ineligible(rec, NVMTL_BLIT_FB_LIMIT);
        return -1;
    }
    nvmtl_drv_blit_op *op = &rec->ops[rec->n_ops++];
    memset(op, 0, sizeof *op);
    op->kind = kind;
    op->src_native_buf = src_nb;
    op->src_va = span->src_va;
    op->src_stride = span->src_stride;
    op->dst_native_buf = dst_nb;
    op->dst_va = span->dst_va;
    op->dst_stride = span->dst_stride;
    op->row_bytes = span->row_bytes;
    op->rows = span->rows;
    op->total_bytes = span->total_bytes;
    op->contiguous = span->contiguous ? 1 : 0;
    return 0;
}

/* ---- Wave 17 W17-NM1: native blit plan + internal render->blit chain ordering -------------------------------- */

typedef struct {
    uint32_t *ib;                              /* heap IB buffer (owned until freed after submit) */
    size_t    ib_dwords;
    uint64_t  p_va[NVMTL_DRV_BLIT_MAX_BUFS];   /* VMID A poison ranges */
    uint64_t  p_sz[NVMTL_DRV_BLIT_MAX_BUFS];
    uint32_t  n_poison;
    uint64_t  total_bytes;
    uint32_t  n_ops;
    nvmtl_drv_blit_kind kinds[NVMTL_DRV_BLIT_MAX_OPS];
} nvmtl_blit_plan;

typedef struct {
    nvmtl_drv_done_ctx   *ctx;
    nvmtl_drv_event_slot *wait_slot;
    nvmtl_drv_event_slot *sig_slot;
    uint64_t              signal_value;
} nvmtl_blit_submit_ctx;

typedef struct nvmtl_render_chain {
    nvmtl_native_event ev;            /* internal ordering event: render retirement -> blit slot wait */
    int                ev_init;
    int                refs;          /* render done + final blit done */
    int                render_status;
    nvmtl_drv_complete_fn final_fn;
    void              *final_user;
} nvmtl_render_chain;

static void nvmtl_render_chain_destroy(nvmtl_render_chain *ch)
{
    if (!ch) return;
    if (ch->ev_init) nvmtl_native_event_destroy(&ch->ev);
    free(ch);
}

static nvmtl_render_chain *nvmtl_render_chain_new(nvmtl_drv_complete_fn final_fn, void *final_user)
{
    nvmtl_render_chain *ch = (nvmtl_render_chain *)calloc(1, sizeof *ch);
    if (!ch) return NULL;
    if (nvmtl_native_event_init(&ch->ev) != 0) {
        free(ch);
        return NULL;
    }
    ch->ev_init = 1;
    ch->refs = 2;
    ch->render_status = (int)NVMTL_PM4_OK;
    ch->final_fn = final_fn;
    ch->final_user = final_user;
    return ch;
}

/* Runs on the async retirement thread when the render (first) slot retires. Signals the internal ordering
 * event so the deferred blit slot can submit only after render retirement; never runs on the commit thread. */
static void nvmtl_chain_render_done(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    nvmtl_render_chain *ch = (nvmtl_render_chain *)user;
    if (!ch) return;
    ch->render_status = (int)status;
    if (ch->ev_init) nvmtl_native_event_signal(&ch->ev, 1ull);
    if (--ch->refs == 0) nvmtl_render_chain_destroy(ch);
}

/* Runs on the async retirement thread when the FINAL (blit) slot retires: combines both segment statuses
 * and invokes the command buffer's completion callback. */
static void nvmtl_chain_final_done(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    nvmtl_render_chain *ch = (nvmtl_render_chain *)user;
    if (!ch) return;
    nvmtl_pm4_status final_st = status;
    if (ch->render_status != (int)NVMTL_PM4_OK) final_st = (nvmtl_pm4_status)ch->render_status;
    nvmtl_drv_complete_fn fn = ch->final_fn;
    void *fu = ch->final_user;
    if (--ch->refs == 0) nvmtl_render_chain_destroy(ch);
    if (fn) fn(fu, seqno, final_st);
}

static nvmtl_blit_fallback_reason nvmtl_vk_native_blit_build_plan(const nvmtl_drv_blit_rec *rec,
                                                                   nvmtl_blit_plan *out)
{
    if (!rec || !out) return NVMTL_BLIT_FB_DISABLED;
    memset(out, 0, sizeof *out);
    if (!rec->candidate) return rec->why != NVMTL_BLIT_FB_NONE ? rec->why : NVMTL_BLIT_FB_INELIGIBLE_OP;
    if (rec->n_ops == 0u) return NVMTL_BLIT_FB_DISABLED;

    /* Build the standalone GFX11 MEC CP-DMA IB into a temporary host buffer and run the strict packet-walk
     * validator BEFORE acquiring any coherence refs or taking a ring slot. On any refusal nothing is submitted.
     * Pre-barrier: CS_PARTIAL_FLUSH + ACQUIRE_MEM(0xC381) so prior compute waves flush to L2.
     * Post-barrier: ACQUIRE_MEM(0xC381) so subsequent compute shaders and host/RADV readers see fresh L2/DRAM. */
    uint32_t *ib = (uint32_t *)malloc((size_t)NVMTL_NATIVE_ASYNC_IB_DWORDS * sizeof(uint32_t));
    if (!ib) return NVMTL_BLIT_FB_NOT_INITIALISED;
    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, NVMTL_NATIVE_ASYNC_IB_DWORDS) != NVMTL_PM4_OK) {
        free(ib);
        return NVMTL_BLIT_FB_NOT_INITIALISED;
    }
    nvmtl_blit_status bst = nvmtl_pm4_gfx11_emit_cs_partial_flush(&cmd);
    if (bst == NVMTL_BLIT_OK) bst = nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, NVMTL_BLIT_GCR_FULL_COMPUTE);
    uint64_t total_bytes = 0;
    for (uint32_t i = 0; i < rec->n_ops && bst == NVMTL_BLIT_OK; i++) {
        const nvmtl_drv_blit_op *op = &rec->ops[i];
        const int raw_wait = (i > 0u) ? 1 : 0;
        if (op->kind == NVMTL_DRV_BLIT_FILL_BUF) {
            bst = nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, op->dst_va, op->total_bytes, op->fill_value,
                                                   raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
        } else if (op->contiguous) {
            bst = nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, op->src_va, op->dst_va, op->total_bytes,
                                                   raw_wait ? NVMTL_BLIT_FLAG_RAW_WAIT : NVMTL_BLIT_FLAG_NONE);
        } else {
            nvmtl_blit_2d_span sp;
            sp.src_va = op->src_va;
            sp.dst_va = op->dst_va;
            sp.src_stride = op->src_stride;
            sp.dst_stride = op->dst_stride;
            sp.row_bytes = op->row_bytes;
            sp.rows = op->rows;
            sp.total_bytes = op->total_bytes;
            sp.contiguous = 0;
            bst = nvmtl_pm4_gfx11_emit_span2d(&cmd, &sp, raw_wait);
        }
        total_bytes += op->total_bytes;
    }
    if (bst == NVMTL_BLIT_OK) bst = nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, NVMTL_BLIT_GCR_FULL_COMPUTE);
    if (bst == NVMTL_BLIT_OK) {
        if ((size_t)cmd.capacity_dwords - (size_t)cmd.count_dwords < (size_t)NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS) {
            bst = NVMTL_BLIT_ERR_IB_OVERFLOW;
        } else {
            cmd.buf[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
            cmd.buf[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
        }
    }
    if (bst != NVMTL_BLIT_OK) {
        free(ib);
        return bst == NVMTL_BLIT_ERR_IB_OVERFLOW ? NVMTL_BLIT_FB_LIMIT
             : bst == NVMTL_BLIT_ERR_UNALIGNED   ? NVMTL_BLIT_FB_UNALIGNED
             : bst == NVMTL_BLIT_ERR_OVERLAP     ? NVMTL_BLIT_FB_OVERLAP
             : NVMTL_BLIT_FB_INELIGIBLE_OP;
    }

    nvmtl_native_poison poison;
    nvmtl_native_poison_reset(&poison);
    for (uint32_t i = 0; i < rec->n_bufs && i < NVMTL_DRV_BLIT_MAX_BUFS; i++) {
        if (rec->bufs[i].vmid_a && rec->bufs[i].size) {
            int p_ovf = 0;
            (void)nvmtl_native_poison_add(&poison, rec->bufs[i].vmid_a, rec->bufs[i].size, &p_ovf);
            if (p_ovf) {
                free(ib);
                return NVMTL_BLIT_FB_VMID_GATE;
            }
            out->p_va[out->n_poison] = rec->bufs[i].vmid_a;
            out->p_sz[out->n_poison] = rec->bufs[i].size;
            out->n_poison++;
        }
    }
    size_t bad_at = 0;
    const size_t ib_dwords = (size_t)cmd.count_dwords;
    bst = nvmtl_pm4_gfx11_blit_validate_ib(ib, ib_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, &poison, NULL, &bad_at);
    if (bst != NVMTL_BLIT_OK || nvmtl_native_ib_scan_poison(ib, ib_dwords, &poison, &bad_at)) {
        free(ib);
        return NVMTL_BLIT_FB_VMID_GATE;
    }
    out->ib = ib;
    out->ib_dwords = ib_dwords;
    out->total_bytes = total_bytes;
    out->n_ops = rec->n_ops;
    for (uint32_t i = 0; i < rec->n_ops && i < NVMTL_DRV_BLIT_MAX_OPS; i++) out->kinds[i] = rec->ops[i].kind;
    return NVMTL_BLIT_FB_NONE;
}

static void nvmtl_vk_native_blit_plan_free(nvmtl_blit_plan *p)
{
    if (!p) return;
    free(p->ib);
    p->ib = NULL;
}

static void nvmtl_vk_native_blit_release_ctx(nvmtl_drv_done_ctx *ctx)
{
    if (!ctx) return;
    for (uint32_t k = 0; k < ctx->n_native_bufs; k++)
        nvmtl_vk_native_buf_release(ctx->native_bufs[k], 0);
    ctx->n_native_bufs = 0;
    if (ctx->signal_metal) CFRelease(ctx->signal_metal);
    ctx->signal_metal = NULL;
    if (ctx->heap) free(ctx);
    else if (ctx->pool_idx >= 0) __atomic_store_n(&g_native_done_used[ctx->pool_idx], 0, __ATOMIC_RELEASE);
}

static void nvmtl_vk_native_blit_note_stats(const nvmtl_blit_plan *plan)
{
    if (!plan) return;
    pthread_mutex_lock(&g_native_blit_stats_lock);
    g_native_blit_stats.blits_native_ok += plan->n_ops;
    g_native_blit_stats.blits_native_cb_submitted++;
    g_native_blit_stats.blits_native_bytes += plan->total_bytes;
    for (uint32_t i = 0; i < plan->n_ops; i++) {
        switch (plan->kinds[i]) {
        case NVMTL_DRV_BLIT_COPY_BUF:   g_native_blit_stats.blits_native_copy_buf++; break;
        case NVMTL_DRV_BLIT_FILL_BUF:   g_native_blit_stats.blits_native_fill_buf++; break;
        case NVMTL_DRV_BLIT_BUF_TO_TEX: g_native_blit_stats.blits_native_buf_to_tex++; break;
        case NVMTL_DRV_BLIT_TEX_TO_BUF: g_native_blit_stats.blits_native_tex_to_buf++; break;
        case NVMTL_DRV_BLIT_TEX_TO_TEX: g_native_blit_stats.blits_native_tex_to_tex++; break;
        }
    }
    pthread_mutex_unlock(&g_native_blit_stats_lock);
}

/* Prepare the done ctx + Metal event slots + native buffer references for a blit submission. Caller holds
 * g_native_drv_lock. On refusal no references are acquired and no done ctx is consumed. */
static nvmtl_blit_fallback_reason nvmtl_vk_native_blit_prepare_submit_locked(
    const nvmtl_drv_blit_rec *rec, nvmtl_drv_complete_fn on_complete, void *user,
    int need_wait_slot, nvmtl_blit_submit_ctx *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!rec || !out) return NVMTL_BLIT_FB_DISABLED;
    if (!nvmtl_vk_native_blit_optin_process()) return NVMTL_BLIT_FB_DISABLED;
    if (!nvmtl_vk_native_ensure_open()) return NVMTL_BLIT_FB_NOT_INITIALISED;

    if (need_wait_slot && rec->has_wait && !rec->wait_satisfied) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        out->wait_slot = nvmtl_drv_event_slot_locked(rec->wait_event, 0);
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!out->wait_slot) return NVMTL_BLIT_FB_INELIGIBLE_OP;
    }
    if (rec->has_signal) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        out->sig_slot = nvmtl_drv_event_slot_locked(rec->signal_event, 1);
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!out->sig_slot) return NVMTL_BLIT_FB_LIMIT;
    }
    nvmtl_drv_done_ctx *ctx = nvmtl_drv_done_ctx_alloc();
    if (!ctx) return NVMTL_BLIT_FB_NOT_INITIALISED;
    ctx->fn = on_complete;
    ctx->user = user;
    if (out->sig_slot) {
        ctx->signal_metal = (void *)CFRetain((CFTypeRef)rec->signal_event);
        ctx->signal_value = rec->signal_value;
        out->signal_value = rec->signal_value;
    }
    for (uint32_t k = 0; k < rec->n_bufs && k < NVMTL_NATIVE_ASYNC_MAX_BINDINGS; k++) {
        nvmtl_vk_native_buf_acquire(rec->bufs[k].native_buf);
        ctx->native_bufs[ctx->n_native_bufs++] = rec->bufs[k].native_buf;
    }
    out->ctx = ctx;
    return NVMTL_BLIT_FB_NONE;
}

int nvmtl_vk_native_blit_commit(nvmtl_drv_blit_rec *rec, nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!rec) {
        nvmtl_vk_blit_fallback_log("commit_null", NVMTL_BLIT_FB_DISABLED, NULL, -1, -1);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_DISABLED);
        return -1;
    }
    nvmtl_blit_plan plan;
    nvmtl_blit_fallback_reason why = nvmtl_vk_native_blit_build_plan(rec, &plan);
    if (why != NVMTL_BLIT_FB_NONE) {
        nvmtl_vk_blit_fallback_log_rec("commit_plan", why, rec);
        nvmtl_vk_native_blit_count_fallback(why);
        return -1;
    }

    pthread_mutex_lock(&g_native_drv_lock);
    nvmtl_blit_submit_ctx sc;
    why = nvmtl_vk_native_blit_prepare_submit_locked(rec, on_complete, user, 1, &sc);
    if (why != NVMTL_BLIT_FB_NONE) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_vk_native_blit_plan_free(&plan);
        nvmtl_vk_blit_fallback_log_rec("commit_prepare", why, rec);
        nvmtl_vk_native_blit_count_fallback(why);
        return -1;
    }

    uint64_t seqno = 0;
    const nvmtl_pm4_status st = nvmtl_native_async_submit_raw_ib(
        g_native_async, plan.ib, plan.ib_dwords, plan.p_va, plan.p_sz, plan.n_poison,
        sc.wait_slot ? &sc.wait_slot->ev : NULL, rec->wait_value,
        sc.sig_slot ? &sc.sig_slot->ev : NULL, rec->signal_value,
        nvmtl_drv_done_trampoline, sc.ctx, &seqno);
    if (st != NVMTL_PM4_OK) {
        nvmtl_vk_native_blit_release_ctx(sc.ctx);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_vk_native_blit_plan_free(&plan);
        const nvmtl_blit_fallback_reason swhy =
            st == NVMTL_PM4_ERR_OVERFLOW ? NVMTL_BLIT_FB_LIMIT
            : st == NVMTL_PM4_ERR_STATE  ? NVMTL_BLIT_FB_VMID_GATE
            : NVMTL_BLIT_FB_NOT_INITIALISED;
        nvmtl_vk_blit_fallback_log_rec("commit_submit", swhy, rec);
        nvmtl_vk_native_blit_count_fallback(swhy);
        return -1;
    }
    if (sc.sig_slot && rec->signal_value > sc.sig_slot->promised) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        if (rec->signal_value > sc.sig_slot->promised) sc.sig_slot->promised = rec->signal_value;
        pthread_mutex_unlock(&g_native_drv_events_lock);
    }
    pthread_mutex_unlock(&g_native_drv_lock);
    nvmtl_vk_native_blit_note_stats(&plan);
    nvmtl_vk_native_blit_plan_free(&plan);
    return 0;
}
void nvmtl_vk_cmd_dispatch(nvk_cmdbuf *c, nvk_pipeline *p, uint32_t gx, uint32_t gy, uint32_t gz)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_cb_diag_pipe(c, p, 2u, 1u);
    c->diag_draw_count++;
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)p->pipe);
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_md_dims(c, 0, p->stex_hi[0], NULL, p->tbany ? p->tbm[0] : NULL, p->stex_dim[0], VK_NULL_HANDLE, NULL),
                             nvmtl_snapshot_set_md_dims(c, 1, p->stex_hi[1], NULL, p->tbany ? p->tbm[1] : NULL, p->stex_dim[1], VK_NULL_HANDLE, NULL), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)p->layout, 0, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->dyn_out);
    // This path reads WorkgroupId raw (no base push constants), so it cannot be chunked. Past the device's group
    // count NAK aborts the whole app inside nak_fill_qmd; refuse the one dispatch loudly instead.
    if ((g_lim.maxComputeWorkGroupCount[1] && gy > g_lim.maxComputeWorkGroupCount[1]) ||
        (g_lim.maxComputeWorkGroupCount[2] && gz > g_lim.maxComputeWorkGroupCount[2]) ||
        (g_lim.maxComputeWorkGroupCount[0] && gx > g_lim.maxComputeWorkGroupCount[0])) {
        nvlog("vk: raw dispatch of %ux%ux%u groups exceeds the device limit — SKIPPED", gx, gy, gz);
        c->skipped++; return;
    }
    /* Stage 0/2 routing (docs/NATIVE-COMPUTE-BACKEND.md). The decision is made and counted, and then the existing
     * RADV dispatch below runs: Stage 2B records the command buffer for the native path but does not yet submit it
     * (the live transport is Phase 2). What the gate buys here is an honest, observable answer per dispatch and per
     * command buffer, and the sticky fallback that keeps a buffer with any ineligible op entirely on radv. */
    {
        nvmtl_native_dispatch nd;
        memset(&nd, 0, sizeof nd);
        nd.wave_size = g_wave.want ? g_wave.want : 64;
        /* LDS is a property of the compiled kernel, not of this record. The native path reads it from the pipeline
         * cache at the point it actually encodes (Stage 2B Phase 2); here it is unknown, and 0 is the value that
         * never refuses a dispatch the gate would otherwise allow. */
        nd.lds_bytes = 0;
        nd.isa_gpu_va = p->native_isa_gpu_va;
        nd.n_storage_buffers = p->native_bda_user_data / 2u;
        nd.n_textures = p->native_textures;
        nd.n_other_bindings = p->native_other_bindings;
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        const nvmtl_backend routed = nvmtl_compute_backend_for(&nd, &why);
        if (routed == NVMTL_BACKEND_NATIVE) {
            if (!tls_native_cb_open) { nvmtl_native_cb_begin(&tls_native_cb, routed); tls_native_cb_open = 1; }
            (void)nvmtl_native_cb_note_dispatch(&tls_native_cb, &nd);
        } else if (tls_native_cb_open) {
            /* A buffer that already started recording falls back with the first reason that fired, which keeps the
             * whole buffer on radv rather than mixing backends inside one submission. */
            (void)nvmtl_native_cb_note_dispatch(&tls_native_cb, &nd);
        }
    }
    pvkCmdDispatch(c->cb, gx, gy, gz);
}

int nvmtl_vk_queue_create(nvk_queue *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g_qfam };
    VKCK(nvmtl_opaque_CreateCommandPool(g_dev, &cpci, NULL, &out->pool), "vkCreateCommandPool");
    return 0;
}

static long double nvmtl_tick_delta(uint64_t value, uint64_t anchor, unsigned bits)
{
    uint64_t d = value - anchor;
    if (bits < 64) d &= (1ull << bits) - 1;
    if (d & (1ull << (bits - 1))) {
        uint64_t magnitude = bits == 64 ? (~d + 1) : ((1ull << bits) - d);
        return -(long double)magnitude;
    }
    return (long double)d;
}
void nvmtl_vk_clock_refresh(void)
{
    if (g_state != 1 || !pvkGetCalibratedTimestampsEXT || !g_timestamp_bits) return;
    pthread_mutex_lock(&g_gpu_clock_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (g_gpu_clock.valid && now >= g_gpu_clock.uptime_ns &&
        now - g_gpu_clock.uptime_ns < 1000000000ull) {
        pthread_mutex_unlock(&g_gpu_clock_lock); return;
    }
    nvmtl_gpu_clock best = {0}, previous = {0};
    unsigned advancing = 0;
    VkCalibratedTimestampInfoEXT info = { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_DEVICE_EXT };
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t tick = 0, deviation = UINT64_MAX;
        uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        VkResult rc = pvkGetCalibratedTimestampsEXT(g_dev, 1, &info, &tick, &deviation);
        uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (rc != VK_SUCCESS || after < before || after - before > 2000000ull || deviation > 1000000ull) break;
        uint64_t error = (after - before + 1) / 2 + deviation;
        if (error > 1000000ull) break;
        nvmtl_gpu_clock sample = { tick, before + (after-before)/2, error,
                                  g_timestamp_bits, g_lim.timestampPeriod, 1 };
        if (previous.valid) {
            long double elapsed = nvmtl_tick_delta(tick, previous.gpu_tick, g_timestamp_bits) * sample.period_ns;
            long double host = (long double)sample.uptime_ns - previous.uptime_ns;
            long double tolerance = (long double)error + previous.uncertainty_ns + 2000;
            if (elapsed <= 0 || fabsl(elapsed - host) > tolerance) break;
            ++advancing;
        }
        previous = sample;
        if (!best.valid || error < best.uncertainty_ns) best = sample;
    }
    g_gpu_clock = advancing == 2 ? best : (nvmtl_gpu_clock){0};
    pthread_mutex_unlock(&g_gpu_clock_lock);
}
static nvmtl_gpu_clock nvmtl_clock_snapshot(void)
{
    pthread_mutex_lock(&g_gpu_clock_lock);
    nvmtl_gpu_clock clock = g_gpu_clock;
    pthread_mutex_unlock(&g_gpu_clock_lock);
    return clock;
}
int nvmtl_vk_interval_seconds(const nvmtl_gpu_interval *t, double *start, double *end)
{
    if (start) *start = 0;
    if (end) *end = 0;
    if (!t || !t->valid || !t->clock.valid || !t->clock.valid_bits || t->clock.valid_bits > 64) return -1;
    long double a = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->start_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double b = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->end_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double error = t->clock.uncertainty_ns;
    if (!isfinite(a) || !isfinite(b) || a <= 0 || b < a) return -1;
    const long double lo = (long double)t->host_before_ns - error, hi = (long double)t->host_after_ns + error, dur = b - a;
    if (a < lo || b > hi) {
        if (dur > hi - lo) return -1;
        if (b > hi) { b = hi; a = b - dur; }
        if (a < lo) { a = lo; b = a + dur; }
    }
    if (start) *start = (double)(a / 1e9L);
    if (end) *end = (double)(b / 1e9L);
    return 0;
}
#define NVMTL_TSPOOL_MAX 256
static VkQueryPool g_tspool[NVMTL_TSPOOL_MAX]; static unsigned g_ntspool; static pthread_mutex_t g_tspool_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned nvmtl_tspool_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_TSPOOL_KEEP"); int v = e ? atoi(e) : NVMTL_TSPOOL_MAX;
        cap = v < 0 ? 0 : v > NVMTL_TSPOOL_MAX ? NVMTL_TSPOOL_MAX : v;
        nvlog("vk: timing query pools recycled (keep <= %d, NVMTL_TSPOOL_KEEP=%s) - one mapped allocation per pool, not per command buffer", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static VkQueryPool nvmtl_tspool_pop(void) {
    VkQueryPool q = VK_NULL_HANDLE;
    if (!nvmtl_tspool_cap()) return q;
    pthread_mutex_lock(&g_tspool_lock); if (g_ntspool) q = g_tspool[--g_ntspool]; pthread_mutex_unlock(&g_tspool_lock);
    return q;
}
static void nvmtl_tspool_push(VkQueryPool q) {
    int kept = 0;
    pthread_mutex_lock(&g_tspool_lock);
    if (g_ntspool < nvmtl_tspool_cap()) { g_tspool[g_ntspool++] = q; kept = 1; }
    pthread_mutex_unlock(&g_tspool_lock);
    if (!kept) pvkDestroyQueryPool(g_dev, q, NULL);
}
// Every caller of nvmtl_vk_cmd_begin sees only -1, and the queue's nil for WindowServer used to carry no cause. The
// reason is logged here with the Vulkan result where there is one. One call site per cause: nvlog throttles by format.
static int nvmtl_cmd_refused(nvmtl_refusal why, int vkresult)
{
    switch (why) {
    case NVMTL_REFUSE_BACKEND_DOWN: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_BACKEND_DOWN, getprogname()); break;
    case NVMTL_REFUSE_POOL:  nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_POOL " (VkResult %d)", getprogname(), vkresult); break;
    case NVMTL_REFUSE_ALLOC: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_ALLOC " (VkResult %d)", getprogname(), vkresult); break;
    case NVMTL_REFUSE_BEGIN: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_BEGIN " (VkResult %d)", getprogname(), vkresult); break;
    default: break;
    }
    return -1;
}
int nvmtl_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out)
{
    (void)q;
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (nvmtl_vk_init()) return nvmtl_cmd_refused(NVMTL_REFUSE_BACKEND_DOWN, 0);
    const uint64_t b0 = nvmtl_perf_now();
    /* Stage 2B: a new command buffer starts a new native record. Without this reset the thread-local record would
     * carry the previous buffer's fallback into the next one, which is the one way a sticky decision could leak
     * across buffers. */
    tls_native_cb_open = 0;
    memset(&tls_native_cb, 0, sizeof tls_native_cb);
    VkCommandPool pool = nvmtl_keep_pool_pop();
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, g_qfam };
    VkResult result = pool != VK_NULL_HANDLE ? VK_SUCCESS : pvkCreateCommandPool(g_dev, &cpci, NULL, &pool);
    if (result != VK_SUCCESS) { nvlog("vk: recording pool creation -> %d", result); return nvmtl_cmd_refused(NVMTL_REFUSE_POOL, result); }
    out->pool = pool;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    result = nvmtl_opaque_AllocateCommandBuffers(g_dev, &ai, &out->cb);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return nvmtl_cmd_refused(NVMTL_REFUSE_ALLOC, result); }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    result = pvkBeginCommandBuffer(out->cb, &bi);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return nvmtl_cmd_refused(NVMTL_REFUSE_BEGIN, result); }
    if (pvkGetCalibratedTimestampsEXT && g_timestamp_bits) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0 };
        VkQueryPool timing = nvmtl_tspool_pop();
        if (timing != VK_NULL_HANDLE || pvkCreateQueryPool(g_dev, &qi, NULL, &timing) == VK_SUCCESS) {
            out->timing_pool = timing;
            pvkCmdResetQueryPool(out->cb, timing, 0, 2);
            pvkCmdWriteTimestamp(out->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing, 0);
        }
    }
    g_cmd_begun++;
    nvmtl_perf_note(NVP_BEGIN, b0, 0);
    return 0;
}

static pthread_mutex_t g_rpv_lock = PTHREAD_MUTEX_INITIALIZER;
static void *nvmtl_rp_variant(nvk_pipeline *p, uint32_t load, uint32_t was)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    {
        static uint32_t seenmrt, seenany;
        if (ncol >= 2 && !(__atomic_fetch_or(&seenmrt, 1u << ncol, __ATOMIC_RELAXED) & (1u << ncol)))
            nvlog("vk: apps2 MRT PASS: %u colour slots (load 0x%x of 0x%x possible, depth %d, stencil %u, samples %u, resolve 0x%x)",
                  ncol, load, keep, p->has_depth, p->has_stencil, p->samples, rmask);
        if (!__atomic_fetch_or(&seenany, 1u, __ATOMIC_RELAXED))
            nvlog("vk: apps2 pass-shape instrument LIVE (first pass: %u colour slot(s), depth %d) — a run with no "
                  "'MRT PASS' line above therefore MEASURED that every render pass in this process had one colour slot",
                  ncol, p->has_depth);
    }
    if (!load) return p->rp;
    pthread_mutex_lock(&g_rpv_lock);
    int legacy = load < 4u; void *rp = legacy ? p->rpv[load] : NULL;
    for (uint32_t i = 0; !legacy && i < p->nrpx; i++) if (p->rpxk[i] == load) { rp = p->rpx[i]; break; }
    if (!rp && !legacy && p->nrpx >= p->crpx && p->crpx < NVMTL_RPX_MAX) {
        uint32_t cap = p->crpx ? p->crpx * 2u : NVMTL_RPX_GROW;
        if (cap > NVMTL_RPX_MAX) cap = NVMTL_RPX_MAX;
        void **gx = (void **)realloc(p->rpx, cap * sizeof *gx);
        if (gx) { p->rpx = gx; uint32_t *gk = (uint32_t *)realloc(p->rpxk, cap * sizeof *gk); if (gk) { p->rpxk = gk; p->crpx = cap; } }
    }
    if (!rp && !legacy && p->nrpx >= p->crpx)
        nvlog("vk: apps2 load variant 0x%x on pipeline %p: rpx holds %u of a DERIVED ceiling of %u and did not grow — "
              "required LOAD variant unavailable; pass will be refused",
              load, (void *)p, p->crpx, NVMTL_RPX_MAX);
    else if (!rp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass(p, load, &made);
        if (r == VK_SUCCESS && legacy) { rp = p->rpv[load] = (void *)made; nvlog("vk: G11 load-action render pass variant %u made (%u colour slot(s), colour %s, depth %s)", load, ncol, (load & 1u) ? "LOAD" : "clear", (load & 2u) ? "LOAD" : "clear"); }
        else if (r == VK_SUCCESS) { rp = (void *)made; p->rpxk[p->nrpx] = load; p->rpx[p->nrpx++] = rp;
            nvlog("vk: apps2 load variant 0x%x made (%u colour slot(s), stencil %s)", load, ncol, (load & NVMTL_LOAD_STENCIL) ? "LOAD" : "clear"); }
        else if (legacy) nvlog("vk: G11 vkCreateRenderPass(variant %u) -> %d — required LOAD variant unavailable", load, r);
        else nvlog("vk: apps2 vkCreateRenderPass(variant 0x%x) -> %d — required LOAD variant unavailable", load, r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (rp && (load & 1u) && was != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && was != VK_IMAGE_LAYOUT_UNDEFINED) {
        static int said; if (!said++) nvlog("vk: G11 a Load pass began on an image resting in layout %u (declared TRANSFER_SRC)", was);
    }
    return rp;
}

int nvmtl_vk_cmd_begin_render_ex(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load)
{ return nvmtl_vk_cmd_begin_render_ms(c, img, p, clear, load, NULL); }
static void nvmtl_clear_colour(VkClearColorValue *cv, uint32_t fmt, const float c[4])
{
    int kind = 0; double lo = 0, hi[4] = { 0, 0, 0, 0 }, m = 0;
    switch (fmt) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UINT: kind = 1; m = 255; break;
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: kind = 1; m = 65535; break;
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32A32_UINT: kind = 1; m = 4294967295.0; break;
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UINT_PACK32: kind = 1; m = -1; break;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: kind = 2; m = 127; break;
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: kind = 2; m = 32767; break;
        case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_SINT: kind = 2; m = 2147483647.0; break;
        default: memcpy(cv->float32, c, 4 * sizeof(float)); return;
    }
    for (int i = 0; i < 4; i++) hi[i] = m < 0 ? (i == 3 ? 3 : 1023) : m;
    for (int i = 0; i < 4; i++) {
        double v = c[i];
        if (kind == 1) { lo = 0; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->uint32[i] = (uint32_t)v; }
        else { lo = -hi[i] - 1; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->int32[i] = (int32_t)v; }
    }
}

static void img_to(nvk_cmdbuf *, nvk_image *, VkImageLayout, VkAccessFlags, VkAccessFlags, VkPipelineStageFlags, VkPipelineStageFlags);
static void nvmtl_private_depth_layout(nvk_cmdbuf *, nvk_image *, VkImageLayout);
static int nvmtl_vk_cmd_begin_pass_impl(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    if (!p->rp || !ps->w || !ps->h) { nvlog("begin_render: apps2 no render pass or a %ux%u pass — pass REFUSED", ps->w, ps->h); return -1; }
    nvmtl_sample_pattern pattern = ps->sample_pattern;
    if (!pattern.count && nvmtl_sample_default(p->samples > 1 ? p->samples : 1, &pattern)) return -1;
    if (!nvmtl_sample_pattern_valid(&pattern) || pattern.count != (p->samples > 1 ? p->samples : 1)) {
        nvlog("sample positions: count/pattern incompatible with render pipeline"); return -1;
    }
    if (nvmtl_sample_pattern_quantize(&pattern, &pattern)) return -1;
    if (ps->sample_pattern.count && !g_sample_locations) {
        /* No programmable-position backend: the pass draws at the standard positions. A pass asking for exactly those
           (what getDefaultSamplePositions returns) is plain MSAA. Any other pattern is drawn at the standard positions
           too, said once, instead of refusing the pass: refusing it left Chess's 4x MSAA passes black. */
        nvmtl_sample_pattern std;
        int same = !nvmtl_sample_default(pattern.count, &std) && !nvmtl_sample_pattern_quantize(&std, &std) &&
                   !memcmp(std.position, pattern.position, pattern.count * sizeof pattern.position[0]);
        static int said;
        if (!same && said++ < 4) nvlog("sample positions: backend unavailable; custom %u-sample pattern drawn at the standard positions", pattern.count);
    }
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        nvk_image *img = ps->col[i], *resolve = ps->res[i];
        if (!img || !ps->colview[i]) { nvlog("begin_render: apps2 the pipeline draws colour attachment %u and the pass has no texture there — pass REFUSED", i); return -1; }
        if (p->samples > 1) {
            if (img->samples != p->samples) { nvlog("begin_render: pipeline has %u samples but the colour target has %u — pass REFUSED", p->samples, img->samples); return -1; }
            if ((rmask & (1u << i)) && resolve && (resolve->samples > 1 || ps->resw[i] != ps->colw[i] || ps->resh[i] != ps->colh[i])) { nvlog("begin_render: resolve texture must be 1-sample and the same size — pass REFUSED"); return -1; }
        } else if (img->samples > 1) { nvlog("begin_render: a 1-sample pipeline on a %u-sample target — pass REFUSED", img->samples); return -1; }
        // The render pass is built in the pipeline's format and the attachment view is in the texture's: Vulkan's render
        // pass begin asserts they are equal, and that assert aborted the app (1.13 crash report, iOS Simulator). WAS a
        // census line only. The pass is refused instead, like the sample-count mismatches above.
        if ((ps->colfmt[i] ? ps->colfmt[i] : img->fmt) != cf[i]) { static int said; if (said++ < 4) nvlog("begin_render: colour %u: the pipeline's format %u draws into a format-%u attachment - pass REFUSED", i, cf[i], ps->colfmt[i] ? ps->colfmt[i] : img->fmt); return -1; }
    }
    if (p->has_depth && !ps->dsview) { nvlog("begin_render: pipeline has a depth attachment but the encoder has no depth texture — pass REFUSED"); return -1; }
    if (p->has_depth && ps->ds) {
        uint32_t ds_s = ps->ds->samples > 1 ? ps->ds->samples : 1u, p_s = p->samples > 1 ? p->samples : 1u;
        if (ds_s != p_s) { nvlog("begin_render: apps2 pipeline has %u samples but the depth target has %u — pass REFUSED", p_s, ds_s); return -1; }
        if (ps->ds->fmt != p->dfmt) { static int said; if (said++ < 4) nvlog("begin_render: apps2 depth: the pipeline's format %u on a format-%u texture (census)", p->dfmt, ps->ds->fmt); }
    }
    nvk_pass full;
    {
        uint32_t add = 0;
        const uint32_t nl = ps->layers > 1 ? ps->layers : 1u;
        for (uint32_t i = 0; i < ncol; i++) {
            nvk_image *img = ps->col[i];
            if (!cf[i] || !img || (ps->load & NVMTL_LOAD_COLOUR(i)) || (ps->colw[i] <= ps->w && ps->colh[i] <= ps->h)) continue;
            if (!c->in_rp && img->mtl_type != 7 && ps->colfmt[i] && ps->colfmt[i] != img->fmt) {
                // Transfer clears use the image format; a full-size empty pass clears in the view's format instead.
                nvk_pass viewclear; memset(&viewclear, 0, sizeof viewclear);
                viewclear.col[0] = img; viewclear.colview[0] = ps->colview[i];
                viewclear.colfmt[0] = ps->colfmt[i];
                viewclear.colw[0] = viewclear.w = ps->colw[i];
                viewclear.colh[0] = viewclear.h = ps->colh[i];
                viewclear.col_level[0] = ps->col_level[i]; viewclear.col_layer[0] = ps->col_layer[i];
                viewclear.layers = nl;
                memcpy(viewclear.clear[0], ps->clear[i], sizeof viewclear.clear[0]);
                if (nvmtl_vk_cmd_empty_pass(c, &viewclear)) return -1;
                add |= NVMTL_LOAD_COLOUR(i);
                continue;
            }
            if (c->in_rp || img->mtl_type == 7 || (ps->colfmt[i] && ps->colfmt[i] != img->fmt)) {
                static int said; if (said++ < 4) nvlog("begin_render: fullclear colour %u (%ux%u) is larger than the %ux%u render area but is a %s — only the area is cleared",
                    i, ps->colw[i], ps->colh[i], ps->w, ps->h, c->in_rp ? "pass in progress" : img->mtl_type == 7 ? "3D slice" : "format view");
                continue;
            }
            VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, ps->col_level[i], 1, ps->col_layer[i], nl };
            VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
            VkClearColorValue cv; nvmtl_clear_colour(&cv, img->fmt, ps->clear[i]);
            pvkCmdClearColorImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &r);
            VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
            img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            add |= NVMTL_LOAD_COLOUR(i);
        }
        if (p->has_depth && ps->ds && !c->in_rp) {
            nvk_image *d = ps->ds;
            const uint32_t dw = (d->w >> ps->ds_level) ? (d->w >> ps->ds_level) : 1u, dh = (d->h >> ps->ds_level) ? (d->h >> ps->ds_level) : 1u;
            const int dl = (ps->load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (ps->load & NVMTL_LOAD_STENCIL) != 0 : dl;
            VkImageAspectFlags all = nvmtl_copy_aspect(d), clr = 0;
            if (d->fmt == VK_FORMAT_D16_UNORM_S8_UINT || d->fmt == VK_FORMAT_D24_UNORM_S8_UINT || d->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
                all |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!dl && (all & VK_IMAGE_ASPECT_DEPTH_BIT)) clr |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (p->has_stencil && !sl && (all & VK_IMAGE_ASPECT_STENCIL_BIT)) clr |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (clr && (dw > ps->w || dh > ps->h)) {
                VkImageSubresourceRange r = { all, ps->ds_level, 1, ps->ds_layer, nl };
                VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    clr == all ? VK_IMAGE_LAYOUT_UNDEFINED : (VkImageLayout)d->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
                VkClearDepthStencilValue dv = { ps->clear_depth, ps->clear_stencil };
                VkImageSubresourceRange rc = r; rc.aspectMask = clr;
                pvkCmdClearDepthStencilImage(c->cb, (VkImage)d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rc);
                VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
                d->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                add |= ((clr & VK_IMAGE_ASPECT_DEPTH_BIT) ? NVMTL_LOAD_DEPTH : 0u) | ((clr & VK_IMAGE_ASPECT_STENCIL_BIT) ? NVMTL_LOAD_STENCIL : 0u);
                if (!p->has_stencil) add |= NVMTL_LOAD_STENCIL;
            }
        }
        if (add) {
            static int said; if (said++ < 8) nvlog("begin_render: fullclear %ux%u render area — Clear attachments 0x%x are larger and were cleared WHOLE, as Apple and AMD do",
                                                   ps->w, ps->h, add);
            full = *ps; full.load |= add; ps = &full;
        }
    }
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        nvk_image *img = ps->col[i];
        if (!img || (i < ncol && cf[i]) || (ps->load & NVMTL_LOAD_COLOUR(i))) continue;
        if (ps->colview[i] == img->view && img->samples <= 1) { if (nvmtl_vk_cmd_clear_image(c, img, ps->clear[i])) nvlog("begin_render: apps2 colour %u clear FAILED", i); }
        else { static int said; if (said++ < 4) nvlog("begin_render: apps2 colour %u is not drawn by this pipeline and is a level/slice/multisample view — its Clear is NOT applied", i); }
    }
    /* Pre-pass layout transitions for LOAD attachments resting in GENERAL or SHADER_READ_ONLY_OPTIMAL
     * (e.g. written by a storage shader or sampled by an earlier pass): the render pass declares
     * TRANSFER_SRC_OPTIMAL for color LOAD and DEPTH_STENCIL_ATTACHMENT_OPTIMAL for depth/stencil LOAD. */
    if (!c->in_rp) {
        for (uint32_t i = 0; i < ncol; i++) {
            nvk_image *img = ps->col[i];
            if (!cf[i] || !img) continue;
            const int ld = (ps->load & NVMTL_LOAD_COLOUR(i)) != 0;
            if (nvmtl_pass_load_needs_pre_barrier(ld, img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) {
                img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            }
        }
        if (p->has_depth && ps->ds) {
            const int dl = (ps->load & NVMTL_LOAD_DEPTH) != 0;
            const int sl = p->has_stencil ? (ps->load & NVMTL_LOAD_STENCIL) != 0 : dl;
            if (nvmtl_pass_load_needs_pre_barrier(dl || sl, ps->ds->layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
                && !(ps->ds->samples > 1 && g_sample_locations)) {
                img_to(c, ps->ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
            }
        }
    }
    if (p->has_depth && ps->ds && ps->ds->samples > 1 && g_sample_locations &&
        (ps->load & (NVMTL_LOAD_DEPTH | NVMTL_LOAD_STENCIL)))
        nvmtl_private_depth_layout(c, ps->ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageView views[2 * NVMTL_NCOL + 2]; uint32_t nviews = 0, was = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    uint32_t prm = 0;
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) if (cf[i] && (rmask & (1u << i)) && ps->res[i] && ps->resview[i]) prm |= 1u << i;
    const int dres = p->samples > 1 && p->has_depth && ps->dres && ps->dresview && (ps->dresmode || ps->sresmode);
    void *rpShape = NULL;
    if (p->samples > 1 && (prm != (rmask & ((1u << ncol) - 1u)) || dres)) {
        rpShape = nvmtl_rp_shape_variant(p, ps->load, prm, dres ? ps->dresmode : 0, dres ? ps->sresmode : 0);
        if (!rpShape) { nvlog("begin_render: par1 no resolve-shape render pass — pass REFUSED"); return -1; }
        static int said; if (said++ < 8) nvlog("begin_render: par1 %u-sample pass resolves colour 0x%x of 0x%x%s", p->samples, prm, rmask, dres ? " + depth/stencil" : "");
    }
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) { was = ps->col[i]->layout; break; }
    void *rpUse = rpShape ? rpShape : nvmtl_rp_variant(p, ps->load, was);
    if (!rpUse) { nvlog("begin_render: required load variant unavailable — pass REFUSED"); return -1; }
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        ps->col[i]->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        views[nviews++] = (VkImageView)ps->colview[i];
    }
    if (p->has_depth) { views[nviews++] = (VkImageView)ps->dsview; if (ps->ds) ps->ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        views[nviews++] = (VkImageView)ps->resview[i]; ps->res[i]->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    if (dres) { views[nviews++] = (VkImageView)ps->dresview; if (ps->dres) ps->dres->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rpShape ? (VkRenderPass)rpShape : p->rp,
        nviews, views, ps->w, ps->h, ps->layers > 1 ? ps->layers : 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    VKCK(pvkCreateFramebuffer(g_dev, &fci, NULL, &fb), "vkCreateFramebuffer");
    c->fb = fb;
    if (c->nfb == c->capfb) {
        unsigned cap = c->capfb ? c->capfb * 2 : 16;
        void **grown = (void **)realloc(c->fbs, cap * sizeof *grown);
        if (grown) { c->fbs = grown; c->capfb = cap; }
    }
    if (c->nfb < c->capfb) c->fbs[c->nfb++] = fb;
    else {

        pvkDestroyFramebuffer(g_dev, fb, NULL); c->fb = NULL;
        nvlog("vk: framebuffer retention allocation failed; pass refused");
        return -1;
    }
    VkClearValue cv[2 * NVMTL_NCOL + 1]; uint32_t ncv = 0; memset(cv, 0, sizeof cv);
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) { nvmtl_clear_colour(&cv[ncv].color, cf[i], ps->clear[i]); ncv++; }
    if (p->has_depth) { cv[ncv].depthStencil.depth = ps->clear_depth; cv[ncv].depthStencil.stencil = ps->clear_stencil; ncv++; }
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, (VkRenderPass)rpUse, c->fb,
        { { 0, 0 }, { ps->w, ps->h } }, ncv, cv };
    c->sample_pattern = pattern;
    VkSampleLocationEXT vkpos[8];
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, vkpos);
    VkAttachmentSampleLocationsEXT attachment = { p->has_depth ? ncv - 1 : 0, locations };
    VkSubpassSampleLocationsEXT subpass = { 0, locations };
    VkRenderPassSampleLocationsBeginInfoEXT location_begin = {
        VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT, NULL,
        p->has_depth ? 1u : 0u, p->has_depth ? &attachment : NULL,
        p->has_depth ? 1u : 0u, p->has_depth ? &subpass : NULL };
    if (g_sample_locations && pattern.count > 1) {

        rbi.pNext = &location_begin;
        pvkCmdSetSampleLocationsEXT(c->cb, &locations);
    }
    { extern int nvmtl_pt_armed(void);
      if (nvmtl_pt_armed() && c->pt_n < 128 && g_timestamp_bits) {
          if (!c->pt_pool) { VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 256, 0 };
              VkQueryPool qp; if (pvkCreateQueryPool(g_dev, &qi, NULL, &qp) == VK_SUCCESS) { pvkCmdResetQueryPool(c->cb, qp, 0, 256); c->pt_pool = (void *)qp; } }
          if (c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n);
              c->pt_w[c->pt_n] = ps->w; c->pt_h[c->pt_n] = ps->h; c->pt_f[c->pt_n] = ncol ? cf[0] : (p->has_depth ? 1000u + p->dfmt : 0u); c->pt_open = 1;
              memset(c->pt_fs[c->pt_n], 0, sizeof c->pt_fs[c->pt_n]); }
      } }
    pvkCmdBeginRenderPass(c->cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    c->in_rp = 1;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) c->fetchview[i] = (i < ncol && cf[i]) ? ps->colview[i] : NULL;
    if (p->pipe) nvmtl_vk_cmd_bind_pipeline(c, p);
    VkViewport vp = { 0, (float)ps->h, (float)ps->w, -(float)ps->h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { ps->w, ps->h } };
    pvkCmdSetViewport(c->cb, 0, 1, &vp); pvkCmdSetScissor(c->cb, 0, 1, &sc);
    return 0;
}
int nvmtl_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    int result = nvmtl_vk_cmd_begin_pass_impl(c, ps, p);
    if (result) c->encoding_error = 1;
    return result;
}
int nvmtl_vk_cmd_begin_render_ms(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load, nvk_image *resolve)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    nvk_pass ps; memset(&ps, 0, sizeof ps);
    ps.col[0] = img; ps.colview[0] = img->view; ps.colw[0] = img->w; ps.colh[0] = img->h;
    if (resolve) { ps.res[0] = resolve; ps.resview[0] = resolve->view; ps.resw[0] = resolve->w; ps.resh[0] = resolve->h; }
    memcpy(ps.clear[0], clear, 4 * sizeof(float));
    ps.dsview = c->depth_view; ps.clear_depth = 1.0f;
    ps.load = load | ((load & NVMTL_LOAD_DEPTH) ? NVMTL_LOAD_STENCIL : 0u);
    ps.w = img->w; ps.h = img->h;
    return nvmtl_vk_cmd_begin_pass(c, &ps, p);
}

int nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (c->nrv == c->caprv) {
        unsigned cap = c->caprv ? c->caprv * 2 : 8;
        void **grown = (void **)realloc(c->rvs, cap * sizeof *grown);
        if (grown) { c->rvs = grown; c->caprv = cap; }
    }
    if (c->nrv < c->caprv) { c->rvs[c->nrv++] = view; return 0; }
    nvlog("vk: apps2 attachment-view list realloc FAILED — view %p destroyed now and its pass REFUSED", view);
    pvkDestroyImageView(g_dev, (VkImageView)view, NULL);
    return -1;
}
int nvmtl_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out, uint32_t *w, uint32_t *h)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: apps2 attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    if ((mips <= 1 && layers <= 1) || ((depth || img->mtl_type == 7) && !level && !slice)) {
        if (!img->view) { nvlog("encoder: apps2 attachment image has no view — pass REFUSED"); return -1; }
        if (mips > 1 || layers > 1 || img->mtl_type == 7) { static int said; if (said++ < 4) nvlog("encoder: apps2 a %s attachment at level 0 slice 0 of a %u-level %u-slice image uses the image's own view (as before)", depth ? "depth/stencil" : "3D", mips, layers); }
        *out = img->view; return 0;
    }
    if (depth) { nvlog("encoder: apps2 a depth/stencil attachment at level %u slice %u is not carried — pass REFUSED", level, slice); return -1; }
    if (img->mtl_type == 7 && !(img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u needs 2D_ARRAY_COMPATIBLE, which this image did not get — pass REFUSED", level, slice);
        return -1; }
    if (img->mtl_type == 7 && mips > 1) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u of a %u-level volume is not carried (a mip's depth is not `layers`) — pass REFUSED", level, slice, mips);
        return -1; }
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    void *v = NULL;
    if (nvmtl_vk_image_view_create_range(img, img->fmt, 0, level, 1, slice, 1, vt, &v)) return -1;
    if (nvmtl_vk_cmd_retire_view(c, v)) return -1;
    *out = v; return 0;
}
int nvmtl_vk_cmd_attachment_view_fmt(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t vkfmt, int a8,
                                     void **out, uint32_t *w, uint32_t *h)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (depth || !vkfmt || vkfmt == img->fmt) return nvmtl_vk_cmd_attachment_view(c, img, depth, level, slice, out, w, h);
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: gl3 format-view attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    if (img->mtl_type == 7) { nvlog("encoder: gl3 a format view of a 3D attachment is not carried — pass REFUSED"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    void *v = NULL;
    if (nvmtl_vk_image_view_create_range(img, vkfmt, a8, level, 1, slice, 1, vt, &v)) return -1;
    if (nvmtl_vk_cmd_retire_view(c, v)) return -1;
    static int said; if (said++ < 4) nvlog("encoder: gl3 colour attachment in its VIEW's format %u over a format-%u image", vkfmt, img->fmt);
    *out = v; return 0;
}
void nvmtl_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out)
{
    uint32_t rmask; memset(out, 0, sizeof *out);
    out->ncol = nvmtl_rt_shape(p, out->cfmts, &rmask);
    while (out->ncol && !out->cfmts[out->ncol - 1]) out->ncol--;
    out->has_depth = p->has_depth ? 1u : 0u; out->dfmt = p->has_depth ? p->dfmt : 0u; out->samples = p->samples > 1 ? p->samples : 1u;
}
int nvmtl_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p)
{ nvk_rtsig s; nvmtl_vk_pipeline_sig(p, &s); return !memcmp(&s, sig, sizeof s); }

static int nvmtl_fmt_stencil(uint32_t f) { return f >= VK_FORMAT_S8_UINT && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }
int nvmtl_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t nlayers,
                                   uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (nlayers <= 1 && !(depth && (level || slice || img->layers > 1 || img->mips > 1)))
        return nvmtl_vk_cmd_attachment_view_fmt(c, img, depth, level, slice, vkfmt, a8, out, w, h);
    if (!nlayers) nlayers = 1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice + nlayers > layers) {
        nvlog("encoder: par1 attachment level %u slices [%u,%u) is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, slice + nlayers, mips, layers);
        return -1; }
    // A layered colour attachment over a 3D texture's depth planes (Metal renderTargetArrayLength > 1 on a 3D texture; Blender
    // Eevee's volume passes) is a 2D-array view of the 3D image's level 0, which Vulkan allows for an image created
    // 2D_ARRAY_COMPATIBLE (all our 3D colour images, nvmtl_vk_image_create). Other levels have fewer planes than `layers`.
    const int vol_layers = img->mtl_type == 7 && !depth && !level && (img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT);
    if (img->mtl_type == 7 && !vol_layers) { nvlog("encoder: par1 a %s 3D attachment is not carried — pass REFUSED", depth ? "depth" : level ? "non-zero-level layered" : "layered (not 2D_ARRAY_COMPATIBLE)"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    void *v = NULL;
    if (depth) {
        VkImageAspectFlags asp = img->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                               : (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (nvmtl_fmt_stencil(img->fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
        VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
            nlayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)img->fmt, { 0 }, { asp, level, 1, slice, nlayers } };
        VkImageView vv = VK_NULL_HANDLE;
        VkResult r = pvkCreateImageView(g_dev, &vci, NULL, &vv);
        if (r != VK_SUCCESS) { nvlog("encoder: par1 depth attachment view level %u slices [%u,%u) -> %d — pass REFUSED", level, slice, slice + nlayers, r); return -1; }
        v = (void *)vv;
    } else {
        uint32_t vt = nlayers > 1 ? (img->mtl_type <= 1 ? 1u : 3u) : (img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u);
        if (nvmtl_vk_image_view_create_range(img, vkfmt ? vkfmt : img->fmt, a8, level, 1, slice, nlayers, vt, &v)) return -1;
    }
    if (nvmtl_vk_cmd_retire_view(c, v)) return -1;
    *out = v; return 0;
}
static VkResolveModeFlagBits nvmtl_resolve_mode(uint32_t mtlp1, int stencil)
{
    if (!mtlp1) return VK_RESOLVE_MODE_NONE;
    uint32_t f = mtlp1 - 1;
    VkResolveModeFlagBits m = stencil ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : f == 1 ? VK_RESOLVE_MODE_MIN_BIT : f == 2 ? VK_RESOLVE_MODE_MAX_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    if (stencil && f == 1) { static int said; if (!said++) nvlog("encoder: par1 MTLMultisampleStencilResolveFilterDepthResolvedSample has no Vulkan mode — stencil resolves sample 0"); }
    uint32_t have = stencil ? g_dsr_stencil_modes : g_dsr_depth_modes;
    if (!(have & m)) { static int said; if (said++ < 4) nvlog("encoder: par1 %s resolve mode 0x%x is not offered by this device (0x%x) — sample 0", stencil ? "stencil" : "depth", m, have); m = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
    return m;
}
static VkResult nvmtl_make_render_pass_shape(const nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode, VkRenderPass *out)
{
    if (!pvkCreateRenderPass2) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription2 atts[2 * NVMTL_NCOL + 2]; uint32_t n = 0;
    VkAttachmentReference2 cref[NVMTL_NCOL], rref[NVMTL_NCOL];
    VkAttachmentReference2 dref = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0 };
    VkAttachmentReference2 drref = dref;
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0 };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            ld ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    VkResolveModeFlagBits dm = VK_RESOLVE_MODE_NONE, sm = VK_RESOLVE_MODE_NONE;
    const uint32_t df = p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT;
    if (ms && p->has_depth && (dmode || smode)) {
        dm = df == VK_FORMAT_S8_UINT ? VK_RESOLVE_MODE_NONE : nvmtl_resolve_mode(dmode, 0);
        sm = p->has_stencil ? nvmtl_resolve_mode(smode, 1) : VK_RESOLVE_MODE_NONE;
        if (dm && sm && dm != sm && !g_dsr_indep) dm = sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        if (p->has_stencil && df != VK_FORMAT_S8_UINT && (!dm || !sm) && !g_dsr_indep_none) { if (!dm) dm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; if (!sm) sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
        drref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)df, VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, dm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, sm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    VkSubpassDescriptionDepthStencilResolve dsr = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE, NULL, dm, sm, &drref };
    VkAttachmentReference2 iref2[NVMTL_NCOL];
    const int fetch = nvmtl_fbfetch_on() && ncol;
    for (uint32_t i = 0; fetch && i < ncol; i++) {
        if (cref[i].attachment != VK_ATTACHMENT_UNUSED) cref[i].layout = VK_IMAGE_LAYOUT_GENERAL;
        iref2[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, cref[i].attachment, VK_IMAGE_LAYOUT_GENERAL,
                                             cref[i].attachment != VK_ATTACHMENT_UNUSED ? VK_IMAGE_ASPECT_COLOR_BIT : 0 };
    }
    VkSubpassDescription2 sp = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, drref.attachment != VK_ATTACHMENT_UNUSED ? (const void *)&dsr : NULL, 0,
        VK_PIPELINE_BIND_POINT_GRAPHICS, 0, fetch ? ncol : 0, fetch ? iref2 : NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL, p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency2 deps2[3] = {
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0, 0 },
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0, 0 },
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT, 0 } };
    const VkSubpassDependency2 light2[2] = { deps2[0], deps2[2] };
    VkRenderPassCreateInfo2 rci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, n, atts, 1, &sp, fetch ? 3u : 2u, deps2, 0, NULL };
    if (nvmtl_rp_light()) { rci.dependencyCount = fetch ? 2u : 1u; rci.pDependencies = light2; }
    return pvkCreateRenderPass2(g_dev, &rci, NULL, out);
}
typedef struct { uint64_t identity; uint32_t load, prm, dmode, smode; void *rp; } nvmtl_shape_rp;
static uint64_t g_shape_identity;
static nvmtl_shape_rp *g_srp; static uint32_t g_nsrp, g_csrp;
#define NVMTL_SRP_MAX 65536
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    void *rp = NULL;
    pthread_mutex_lock(&g_rpv_lock);
    if (!p->shape_identity) {
        if (g_shape_identity == UINT64_MAX) { pthread_mutex_unlock(&g_rpv_lock); return NULL; }
        p->shape_identity = ++g_shape_identity;
    }
    for (uint32_t i = 0; i < g_nsrp; i++)
        if (g_srp[i].identity == p->shape_identity && g_srp[i].load == load && g_srp[i].prm == prm && g_srp[i].dmode == dmode && g_srp[i].smode == smode) { rp = g_srp[i].rp; break; }
    if (!rp && g_nsrp == g_csrp && g_csrp < NVMTL_SRP_MAX) {
        uint32_t cap = g_csrp ? g_csrp * 2u : 16u;
        nvmtl_shape_rp *gx = (nvmtl_shape_rp *)realloc(g_srp, cap * sizeof *gx);
        if (gx) { g_srp = gx; g_csrp = cap; }
    }
    if (!rp && g_nsrp < g_csrp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass_shape(p, load, prm, dmode, smode, &made);
        if (r == VK_SUCCESS) {
            g_srp[g_nsrp++] = (nvmtl_shape_rp){ p->shape_identity, load, prm, dmode, smode, (void *)made }; rp = (void *)made;
            nvlog("vk: par1 resolve-shape render pass made (%u colour slot(s), %u samples, resolves colour 0x%x of 0x%x, depth filter %d, stencil filter %d, load 0x%x)",
                  ncol, p->samples, prm, rmask, (int)dmode - 1, (int)smode - 1, load);
        } else nvlog("vk: par1 resolve-shape vkCreateRenderPass2 -> %d (%s)", r, pvkCreateRenderPass2 ? "the device refused it" : "vkCreateRenderPass2 not loaded");
    } else if (!rp) nvlog("vk: par1 resolve-shape list full (%u) — this pass is REFUSED", g_nsrp);
    pthread_mutex_unlock(&g_rpv_lock);
    return rp;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer,
                                         uint32_t layerCount, uint32_t mtl_view_type, const uint8_t mtl_swz[4], void **out_view)
{
    void *v = NULL;
    if (nvmtl_vk_image_view_create_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, &v)) return -1;
    pvkDestroyImageView(g_dev, (VkImageView)v, NULL);
    static const VkComponentSwizzle a8map[6] = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ZERO,
                                                 VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
    VkComponentSwizzle m[4];
    for (int i = 0; i < 4; i++) {
        uint8_t s = mtl_swz[i] <= 5 ? mtl_swz[i] : (uint8_t)(2 + i);
        m[i] = a8 ? a8map[s] : (VkComponentSwizzle)(s + 1);
    }
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    VkImageViewType vt = mtl_view_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_view_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : (mtl_view_type == 3 || mtl_view_type == 8) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                       : mtl_view_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_view_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_view_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    if (mtl_view_type == 7) layerCount = 1;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, { m[0], m[1], m[2], m[3] },
        { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(swizzle)");
    if (vg < 0) return -1;
    if (vg > 0) {
        uci.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT; vci.pNext = &uci; }
    else { uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
               (VkImageUsageFlags)(img->usage ? img->usage : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT };
           if (uci.usage) vci.pNext = &uci; }
    VkImageView vv = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &vv), "vkCreateImageView(swizzle)");
    *out_view = vv;
    return 0;
}
int nvmtl_vk_pass_kind(const nvk_pass *ps)
{
    int legacy = ps->col[0] && ps->colview[0] == ps->col[0]->view && !ps->res[0] && !ps->ds && !ps->dsview;
    int allLoad = 1, anyRes = 0, any = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        if (i) legacy = 0;
        any = 1;
        if (!(ps->load & NVMTL_LOAD_COLOUR(i))) allLoad = 0;
        if (ps->res[i]) anyRes = 1;
    }
    if (ps->ds) {
        any = 1;
        if (!(ps->load & NVMTL_LOAD_DEPTH) || (nvmtl_fmt_stencil(ps->ds->fmt) && !(ps->load & NVMTL_LOAD_STENCIL))) allLoad = 0;
    }
    if (ps->dres || ps->layers > 1) { legacy = 0; anyRes |= ps->dres != NULL; }
    if (legacy) return 0;
    if (!any || (allLoad && !anyRes)) return 1;
    return 2;
}
#define NVMTL_NSHAPE 32
static struct { nvk_rtsig k; uint32_t rmask; nvk_pipeline p; } g_shapes[NVMTL_NSHAPE]; static uint32_t g_nshapes;
int nvmtl_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    nvk_rtsig k; memset(&k, 0, sizeof k); uint32_t rmask = 0, samples = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        uint32_t s = ps->col[i]->samples > 1 ? ps->col[i]->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        uint32_t vf = ps->colfmt[i] ? ps->colfmt[i] : ps->col[i]->fmt;
        samples = s; k.cfmts[i] = vf; k.ncol = i + 1;
        if (ps->res[i]) { uint32_t rf = ps->resfmt[i] ? ps->resfmt[i] : ps->res[i]->fmt;
            if (s > 1 && rf != vf) { nvlog("encoder: emptyfmt a pass with no draws resolves format %u into format %u — REFUSED (Vulkan and Metal both require one format)", vf, rf); return -1; }
            rmask |= 1u << i; }
    }
    if (ps->ds) {
        uint32_t s = ps->ds->samples > 1 ? ps->ds->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        samples = s; k.has_depth = 1; k.dfmt = ps->ds->fmt;
    }
    k.samples = samples ? samples : 1u;
    if (k.samples == 1) rmask = 0;
    pthread_mutex_lock(&g_rpv_lock);
    nvk_pipeline *p = NULL;
    for (uint32_t i = 0; i < g_nshapes; i++) if (!memcmp(&g_shapes[i].k, &k, sizeof k) && g_shapes[i].rmask == rmask) { p = &g_shapes[i].p; break; }
    if (!p && g_nshapes < NVMTL_NSHAPE) {
        nvk_pipeline *q = &g_shapes[g_nshapes].p; memset(q, 0, sizeof *q);
        q->ncol = k.ncol; memcpy(q->cfmts, k.cfmts, sizeof q->cfmts); q->cfmt = k.cfmts[0];
        q->has_depth = (int)k.has_depth; q->dfmt = k.dfmt; q->has_stencil = (uint32_t)nvmtl_fmt_stencil(k.dfmt); q->samples = k.samples; q->rmask = rmask;
        VkRenderPass made = VK_NULL_HANDLE; VkResult r = nvmtl_make_render_pass(q, 0, &made);
        if (r == VK_SUCCESS) { q->rp = (void *)made; g_shapes[g_nshapes].k = k; g_shapes[g_nshapes].rmask = rmask; g_nshapes++; p = q; }
        else nvlog("encoder: apps2 empty-pass vkCreateRenderPass -> %d", r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (!p) { static int said; if (!said++) nvlog("encoder: apps2 no empty pass for this shape (%u kept) — its clears and resolves are NOT applied", g_nshapes); return -1; }
    if (nvmtl_vk_cmd_begin_pass(c, ps, p)) return -1;
    nvmtl_vk_cmd_end_render(c);
    return 0;
}
int nvmtl_vk_cmd_begin_render(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4])
{ return nvmtl_vk_cmd_begin_render_ex(c, img, p, clear, 0); }
void nvmtl_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    /* Vulkan requires minDepth/maxDepth in [0,1] and NVK asserts it (nvk_emit_viewport "0.0 <= zmin && zmin <= 1.0");
       Apple GPUs take any value. 1.10 crash reports (10-11, RTX 4060): mediaanalysisd's Live Text draw aborted there on
       every run. The !(>=) form also sends NaN to Metal's defaults, 0 and 1. */
    if (!(zn >= 0.0f)) zn = 0.0f; else if (zn > 1.0f) zn = 1.0f;
    if (!(zf >= 0.0f)) zf = isnan(zf) ? 1.0f : 0.0f; else if (zf > 1.0f) zf = 1.0f;
    VkViewport vp = { x, y + h, w, -h, zn, zf }; pvkCmdSetViewport(c->cb, 0, 1, &vp);
}
static void nvmtl_vk_zero_dummies(void)
{
    static int done;
    if (done) return;
    nvk_image *imgs[2 + NVMTL_DUMMY_BACKING_COUNT] = {
        &g_dummyImg,
        g_dummyStex.view ? &g_dummyStex : NULL,
        g_dummyStexPool[NVMTL_DUMMY_BACKING_1D].img ? &g_dummyStexPool[NVMTL_DUMMY_BACKING_1D] : NULL,
        g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE].img ? &g_dummyStexPool[NVMTL_DUMMY_BACKING_2D_CUBE] : NULL,
        g_dummyStexPool[NVMTL_DUMMY_BACKING_3D].img ? &g_dummyStexPool[NVMTL_DUMMY_BACKING_3D] : NULL
    };
    const int nimgs = (int)(sizeof imgs / sizeof imgs[0]);
    VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, g_qfam };
    if (pvkCreateCommandPool(g_dev, &cpci, NULL, &pool) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateCommandPool failed; an unbound texture still samples uninitialised memory"); return; }
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    if (pvkAllocateCommandBuffers(g_dev, &cbai, &cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkAllocateCommandBuffers failed; an unbound texture still samples uninitialised memory"); pvkDestroyCommandPool(g_dev, pool, NULL); return; }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkBeginCommandBuffer failed; an unbound texture still samples uninitialised memory"); pvkDestroyCommandPool(g_dev, pool, NULL); return; }
    VkClearColorValue zero; memset(&zero, 0, sizeof zero);
    for (int k = 0; k < nimgs; k++) {
        if (!imgs[k] || !imgs[k]->img) continue;
        const int is_stex = (imgs[k] != &g_dummyImg);
        const uint32_t layers = (imgs[k]->mtl_type == 7u) ? 1u : (imgs[k]->layers ? imgs[k]->layers : 1u);
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers };
        VkImageLayout fin = is_stex ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkAccessFlags finAccess = is_stex ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_SHADER_READ_BIT;
        VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
        pvkCmdClearColorImage(cb, (VkImage)imgs[k]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        VkImageMemoryBarrier toFin = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, finAccess, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fin,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &toFin);
    }
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkEndCommandBuffer failed; an unbound texture still samples uninitialised memory"); pvkDestroyCommandPool(g_dev, pool, NULL); return; }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (pvkCreateFence(g_dev, &fci, NULL, &fence) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateFence failed; an unbound texture still samples uninitialised memory"); pvkDestroyCommandPool(g_dev, pool, NULL); return; }
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    VkResult sr = pvkQueueSubmit(g_queue, 1, &si, fence);
    if (sr != VK_SUCCESS) { nvlog("vk: dummy zero-fill FAILED — vkQueueSubmit -> %d; an unbound texture still samples uninitialised memory", sr); pvkDestroyFence(g_dev, fence, NULL); pvkDestroyCommandPool(g_dev, pool, NULL); return; }
    VkResult wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, 2000000000ull);
    pvkDestroyFence(g_dev, fence, NULL);
    pvkDestroyCommandPool(g_dev, pool, NULL);
    if (wr != VK_SUCCESS) { nvlog("vk: dummy zero-fill did not complete — vkWaitForFences -> %d; an unbound texture may still sample uninitialised memory", wr); return; }
    for (int k = 0; k < nimgs; k++) {
        if (!imgs[k] || !imgs[k]->img) continue;
        imgs[k]->layout = (imgs[k] != &g_dummyImg) ? (uint32_t)VK_IMAGE_LAYOUT_GENERAL : (uint32_t)VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    done = 1;
    nvlog("vk: dummy images ZEROED and transitioned (sampled -> SHADER_READ_ONLY_OPTIMAL%s) — a declared-but-unbound texture now reads opaque black, not uninitialised VRAM",
          g_dummyStex.view ? ", storage pool (1D/2D/2DArray/3D/Cube/CubeArray) -> GENERAL" : "; no storage dummy");
}

int nvmtl_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4])
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &toDst);
    VkClearColorValue cv; nvmtl_clear_colour(&cv, img->fmt, clear);
    pvkCmdClearColorImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &toSrc);
    img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    return 0;
}

/*
 * Stencil export ([[stencil]] fragment output) on hardware without it. NVIDIA GPUs cannot export stencil from a fragment
 * shader (NVIDIA's own drivers expose neither GL_ARB_ nor VK_EXT_shader_stencil_export), but Metal guarantees it and
 * apps rely on it: Blender's Metal backend hard-codes it, and Eevee classifies its G-buffer with it, so every lit
 * surface rendered black (#152). The translator turns the export into "discard unless (value & bit)", the bit pushed at
 * offset 160; a draw is then replayed the way Blender itself does where export is missing: once with reference 0 (which
 * clears the write-masked bits, and writes colour and depth as the draw would), then once per write-mask bit, with only
 * that bit writable, that bit as the reference, and depth writes off.
 */
#define NVMTL_SEMU_DRAW(c, DRAW) do { \
    if ((c)->skip_group) break; \
    if (!(c)->semu_layout) { DRAW; break; } \
    uint32_t z_ = 0; const uint32_t m_ = (c)->st_wmask[0] | (c)->st_wmask[1]; \
    pvkCmdPushConstants((c)->cb, (VkPipelineLayout)(c)->semu_layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4, &z_); \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0); \
    DRAW; \
    if (m_) { pvkCmdSetDepthWriteEnable((c)->cb, VK_FALSE); \
        for (uint32_t b_ = 1; b_ <= 0x80u; b_ <<= 1) { if (!(m_ & b_)) continue; \
            pvkCmdPushConstants((c)->cb, (VkPipelineLayout)(c)->semu_layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4, &b_); \
            pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_wmask[0] & b_); \
            pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_wmask[1] & b_); \
            pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_AND_BACK, b_); \
            DRAW; } \
        pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_wmask[0]); \
        pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_wmask[1]); \
        pvkCmdSetDepthWriteEnable((c)->cb, (c)->depth_write ? VK_TRUE : VK_FALSE); } \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_ref[0]); \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_ref[1]); \
} while (0)
/*
 * Metal orders [[color(n)]] reads per pixel between the primitives of one draw: a fragment reads what every earlier
 * triangle of the same draw wrote there. An input attachment read here is not ordered within a draw, and NVK has neither
 * rasterization-order attachment access nor fragment shader interlock. Core Animation draws a text cell's background, its
 * glyph and the cursor in one draw, so a later triangle could read the pixel before the erase landed and put the old
 * cursor's edge back (a one-pixel line left in Terminal). Small triangle-list draws whose pipeline reads the attachments
 * are drawn one triangle (and instance) at a time behind the same by-region barrier used between draws. Draws over
 * NVMTL_FETCH_SPLIT_MAX triangles (default 256; a game's full-screen blend) stay whole: splitting them would cost far more
 * than the ordering is worth there. NVMTL_FETCH_UNORDERED=1 draws every one whole.
 */
static int nvmtl_fetch_split(nvk_cmdbuf *c, uint32_t count, uint32_t instances)
{
    static int unordered = -1, maxTris = -1;
    if (unordered < 0) { const char *e = getenv("NVMTL_FETCH_UNORDERED"); unordered = e && e[0] == '1'; }
    if (maxTris < 0) { const char *e = getenv("NVMTL_FETCH_SPLIT_MAX"); maxTris = e ? atoi(e) : 256; if (maxTris < 0) maxTris = 0; }
    if (!c->fetch_draw || unordered) return 0;
    if (c->topo != 3) {
        static int said; if (said++ < 2) nvlog("vk: framebuffer fetch draw of MTLPrimitiveType %u is drawn whole - "
                                               "overlapping primitives in it can read stale colour", c->topo);
        return 0;
    }
    const uint64_t tris = (uint64_t)(count / 3) * instances;
    if (tris > (uint64_t)maxTris) {
        static int said2; if (said2++ < 2) nvlog("vk: framebuffer fetch draw of %llu triangles drawn whole (split limit %d)",
                                                 (unsigned long long)tris, maxTris);
        return 0;
    }
    return count > 3 || instances > 1;
}
void nvmtl_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (c->nobind) return;
    c->diag_draw_count++;
    const uint32_t n = instances ? instances : 1;
    if (nvmtl_fetch_split(c, count, n)) {
        for (uint32_t k = 0; k < n; k++) for (uint32_t i = 0; i + 3 <= count; i += 3) {
            if (k || i) nvmtl_fetch_barrier(c);
            NVMTL_SEMU_DRAW(c, pvkCmdDraw(c->cb, 3, 1, first + i, baseInstance + k));
        }
        return;
    }
    NVMTL_SEMU_DRAW(c, pvkCmdDraw(c->cb, count, n, first, baseInstance));
}
void nvmtl_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    VkRect2D r = { { x, y }, { w, h } }; pvkCmdSetScissor(c->cb, 0, 1, &r);
}
void nvmtl_vk_cmd_reapply_sample_locations(nvk_cmdbuf *c)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (!c || !g_sample_locations || c->sample_pattern.count <= 1u) return;
    VkSampleLocationEXT vkpos[8];
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&c->sample_pattern, vkpos);
    pvkCmdSetSampleLocationsEXT(c->cb, &locations);
}
/* Item 265 P1: bounded attribution recording (no heap; fixed slots). */
void nvmtl_vk_cmd_note_surface(nvk_cmdbuf *c, uint32_t surface_id)
{
    if (!c || !surface_id) return;
    for (uint32_t i = 0; i < c->diag_surface_n && i < 4u; i++)
        if (c->diag_surfaces[i] == surface_id) return;
    if (c->diag_surface_n >= 4u) return;
    c->diag_surfaces[c->diag_surface_n++] = surface_id;
}
static void nvmtl_cb_diag_pipe(nvk_cmdbuf *c, const nvk_pipeline *p, uint32_t kind, uint32_t shaders)
{
    if (!c || !p) return;
    c->diag_pipe_kind = kind;
    c->diag_pipe_hash = p->shape_identity;
    c->diag_shader_count = shaders;
}
void nvmtl_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p) {
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (!c || !p || !p->pipe) return;
    nvmtl_cb_diag_pipe(c, p, 1u, p->tess ? 4u : 2u);
    nvmtl_g12_pipe_state prev = {
        c->graphics_pipeline, c->graphics_layout, c->graphics_tess,
        c->graphics_has_depth, c->graphics_has_stencil, c->graphics_vin_dyn,
        c->graphics_fetch_mask, c->graphics_fetch_zero, c->graphics_stencil_emu,
        c->graphics_samples
    };
    nvmtl_g12_pipe_state next = {
        p->pipe, p->layout, p->tess,
        (uint32_t)(p->has_depth ? 1u : 0u), p->has_stencil, p->vin_dyn,
        p->fetch_mask, p->fetch_zero, p->stencil_emu,
        p->samples > 1u ? p->samples : 1u
    };
    nvmtl_g12_switch_plan plan;
    nvmtl_g12_plan_switch(&prev, &next, &plan);
    if (!plan.rebind_pipeline) return;
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)p->pipe);
    if (plan.invalidate_graphics_sets) {
        c->graphics_layout = NULL;
        c->graphics_set_count = 0;
        c->graphics_offset_count = 0;
        c->graphics_sets[0] = c->graphics_sets[1] = c->graphics_sets[2] = NULL;
    }
    if (plan.clear_stale_semu) c->semu_layout = NULL;
    if (plan.clear_stale_fetch_draw) c->fetch_draw = 0;
    if (plan.reset_tess_topology) {
        pvkCmdSetPrimitiveTopology(c->cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        pvkCmdSetPrimitiveRestartEnable(c->cb, VK_FALSE);
        c->topo = 3u;
    }
    if (plan.reapply_sample_locations) nvmtl_vk_cmd_reapply_sample_locations(c);
    c->graphics_pipeline = p->pipe;
    c->graphics_tess = next.tess;
    c->graphics_has_depth = next.has_depth;
    c->graphics_has_stencil = next.has_stencil;
    c->graphics_vin_dyn = next.vin_dyn;
    c->graphics_fetch_mask = next.fetch_mask;
    c->graphics_fetch_zero = next.fetch_zero;
    c->graphics_stencil_emu = next.stencil_emu;
    c->graphics_samples = next.samples;
}
int nvmtl_vk_cmd_set_topology(nvk_cmdbuf *c, unsigned mtlType) {
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    static const VkPrimitiveTopology map[5] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    if (c->nobind) return 0;
    if (mtlType > 4) { static int said; if (said++ < 4) nvlog("G14 draw: unknown MTLPrimitiveType %u — NOT drawn", mtlType); return -1; }
    if (mtlType < 3 && !g_topo_any) { static int said2; if (said2++ < 4) nvlog("G14 draw: point/line primitives need "
        "dynamicPrimitiveTopologyUnrestricted, which this device does not report — NOT drawn (was: rasterised as triangles)"); return -1; }
    c->topo = mtlType;
    pvkCmdSetPrimitiveTopology(c->cb, map[mtlType]);
    pvkCmdSetPrimitiveRestartEnable(c->cb, (mtlType == 2 || mtlType == 4) && !c->restart_off ? VK_TRUE : VK_FALSE);
    if (mtlType != 3) { static int told[5]; if (!told[mtlType]++) nvlog("G14 first draw of MTLPrimitiveType %u in this process", mtlType); }
    return 0;
}
int nvmtl_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (c->nobind || !p || !p->vin_mask) return 0;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < NVMTL_NVIN; i++) if (p->vin_mask & (1u << i)) {
        nvmtl_slot *sl = t ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h) { static int said; if (said++ < 8) nvlog("G16 draw: the pipeline fetches vertex "
            "attributes from buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        VkBuffer b = (VkBuffer)sl->h; VkDeviceSize off = sl->off;
        if (!p->vin_dyn) { pvkCmdBindVertexBuffers(c->cb, i, 1, &b, &off); continue; }
        VkDeviceSize st = p->vin_stride[i];
        if (p->vin_dyn & (1u << i)) {
            if (!vstride || !(vset & (1u << i))) { static int said; if (said++ < 8) nvlog("apps-dyn draw: buffer index %u has a dynamic stride "
                "(MTLBufferLayoutStrideDynamic) and no attributeStride was set there — NOT drawn", i); return -1; }
            st = vstride[i];
            if (st > g_lim.maxVertexInputBindingStride) { static int said; if (said++ < 8) nvlog("apps-dyn draw: attributeStride %llu at "
                "buffer index %u is past maxVertexInputBindingStride %u — NOT drawn", (unsigned long long)st, i, g_lim.maxVertexInputBindingStride); return -1; }
        }
        pvkCmdBindVertexBuffers2(c->cb, i, 1, &b, &off, NULL, &st);
    }
    return 0;
}
void nvmtl_vk_cmd_set_cull(nvk_cmdbuf *c, int mode)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    int m = mode & 3;
    pvkCmdSetCullMode(c->cb, m == 1 ? VK_CULL_MODE_FRONT_BIT : m == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
    pvkCmdSetFrontFace(c->cb, (mode & 4) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
}
// An index offset at or past the end of the index buffer: Vulkan's whole-size bind then underflows to a range over
// 4 GB and NVK's assert aborted the app (1.13 crash report, a video app drawing through OpenGL). Metal treats such a draw
// as invalid; it is skipped here and logged once.
static int nvmtl_index_range_ok(const nvk_buffer *idx, size_t offset)
{
    if (idx && idx->buf && offset < idx->size && idx->size - offset <= 0xffffffffull) return 1;
    static int told; if (!told++) nvlog("draw: index offset %zu outside its %llu-byte buffer - draw skipped", offset,
                                        (unsigned long long)(idx ? idx->size : 0));
    return 0;
}
void nvmtl_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32,
                               uint32_t instances, int32_t baseVertex, uint32_t baseInstance)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (!nvmtl_index_range_ok(idx, offset)) return;
    pvkCmdBindIndexBuffer(c->cb, (VkBuffer)idx->buf, offset, is32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    if (c->nobind) return;
    const uint32_t n = instances ? instances : 1;
    if (nvmtl_fetch_split(c, count, n)) {
        for (uint32_t k = 0; k < n; k++) for (uint32_t i = 0; i + 3 <= count; i += 3) {
            if (k || i) nvmtl_fetch_barrier(c);
            NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexed(c->cb, 3, 1, i, baseVertex, baseInstance + k));
        }
        return;
    }
    NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexed(c->cb, count, n, 0, baseVertex, baseInstance));
}

void nvmtl_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4])
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    pvkCmdSetBlendConstants(c->cb, rgba);
}
void nvmtl_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    c->st_ref[0] = front; c->st_ref[1] = back;
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_FRONT_BIT, front);
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_BACK_BIT, back);
}
void nvmtl_vk_cmd_set_stencil(nvk_cmdbuf *c, int enable, const uint32_t *f, const uint32_t *b)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    const uint32_t *o[2] = { f, b }; const VkStencilFaceFlags face[2] = { VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT };
    pvkCmdSetStencilTestEnable(c->cb, enable ? VK_TRUE : VK_FALSE);
    for (int i = 0; i < 2; i++) {
        pvkCmdSetStencilOp(c->cb, face[i], (VkStencilOp)o[i][1], (VkStencilOp)o[i][3], (VkStencilOp)o[i][2], (VkCompareOp)o[i][0]);
        pvkCmdSetStencilCompareMask(c->cb, face[i], o[i][4]);
        pvkCmdSetStencilWriteMask(c->cb, face[i], o[i][5]);
        c->st_wmask[i] = enable ? o[i][5] : 0;
    }
}
void nvmtl_vk_cmd_set_depth_bias(nvk_cmdbuf *c, float constant, float slope, float clamp)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    pvkCmdSetDepthBiasEnable(c->cb, constant != 0.0f || slope != 0.0f);
    pvkCmdSetDepthBias(c->cb, constant, clamp, slope);
}
void nvmtl_vk_cmd_set_line_width(nvk_cmdbuf *c, float w)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (!g_wide) return;
    float px = !(w >= 1.0f) ? 1.0f : w > 64.0f ? 64.0f : (float)(int)(w + 0.5f);
    pvkCmdSetLineWidth(c->cb, px);
}

int nvmtl_vk_fill_buffer(nvk_queue *q, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_fill_buffer(&c, b, offset, size, value)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c);
static void nvmtl_counter_retire(nvk_cmdbuf *c);
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset);
static int g_pt_left; static uint64_t g_pt_seq;
void nvmtl_vk_pt_note(nvk_cmdbuf *c, uint32_t fs)
{
    if (!c || !c->pt_open || !c->pt_pool || c->pt_n >= 128 || !fs) return;
    for (unsigned k = 0; k < 4; k++) { if (c->pt_fs[c->pt_n][k] == fs) return; if (!c->pt_fs[c->pt_n][k]) { c->pt_fs[c->pt_n][k] = fs; return; } }
}
int nvmtl_pt_armed(void)
{
    static uint64_t next; uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (g_pt_left <= 0 && now >= next) { next = now + 250000000ull;
        if (access("/tmp/nvmtl-passtime-request", F_OK) == 0) { unlink("/tmp/nvmtl-passtime-request"); g_pt_left = 400; nvlog("passtime: ARMED for 400 passes"); } }
    return g_pt_left > 0;
}
void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c) {
    if (!NVMTL_CMD_CB_READY(c)) return;
    pvkCmdEndRenderPass(c->cb); c->in_rp = 0;
    if (c->pt_open && c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n + 1); c->pt_n++; c->pt_open = 0; g_pt_left--; }
    (void)nvmtl_counter_flush(c); }

static void nvmtl_cmd_retire(nvk_cmdbuf *c)
{
    nvmtl_counter_retire(c);
    nvmtl_vk_cmd_retire_occlusion(c);
    if (c->timing_pool) {
        nvmtl_tspool_push((VkQueryPool)c->timing_pool);
        c->timing_pool = NULL;
    }
    for (unsigned i = 0; i < c->nfb; i++) pvkDestroyFramebuffer(g_dev, (VkFramebuffer)c->fbs[i], NULL);
    free(c->fbs); c->fbs = NULL; c->nfb = c->capfb = 0; c->fb = NULL;
    for (unsigned i = 0; i < c->nrv; i++) pvkDestroyImageView(g_dev, (VkImageView)c->rvs[i], NULL);
    free(c->rvs); c->rvs = NULL; c->nrv = c->caprv = 0;
    if (c->ndcache) {
        pthread_mutex_lock(&g_desc_lock);
        VkDescriptorSet back[NVMTL_DESC_BATCH_MAX];
        for (unsigned i = 0; i < c->ndcache && i < NVMTL_DESC_BATCH_MAX; i++) back[i] = (VkDescriptorSet)c->dcache[i];
        pvkFreeDescriptorSets(g_dev, (VkDescriptorPool)c->dcachepool, c->ndcache, back);
        pthread_mutex_unlock(&g_desc_lock);
        c->ndcache = 0; c->dcachepool = NULL;
    }
    if (c->nsets) {
        pthread_mutex_lock(&g_desc_lock);
        for (unsigned i = 0; i < c->nsets;) {
            VkDescriptorPool p = (VkDescriptorPool)c->sets[i].pool; VkDescriptorSet run[256]; unsigned n = 0;
            while (i < c->nsets && c->sets[i].pool == (void *)p && n < 256) run[n++] = (VkDescriptorSet)c->sets[i++].set;
            pvkFreeDescriptorSets(g_dev, p, n, run);
        }
        pthread_mutex_unlock(&g_desc_lock);
    }
    free(c->sets); c->sets = NULL; c->nsets = c->capsets = 0; c->nobind = 0; c->skipped = 0;
    free(c->table); c->table = NULL;
    nvmtl_address_page *page = c->address_pages;
    const int keep = nvmtl_keep_verdict(c->wseq);
    while (page) { nvmtl_address_page *next = page->next;
        if (keep >= 0 && !(keep > 0 && nvmtl_keep_page_push(page))) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); }
        page = next; }
    c->address_pages = NULL; c->address_count = 0;
    if (c->cb && c->pool) {
        VkCommandBuffer cb = (VkCommandBuffer)c->cb;
        pvkFreeCommandBuffers(g_dev, (VkCommandPool)c->pool, 1, &cb);
        if (keep >= 0 && !(keep > 0 && nvmtl_keep_pool_push((VkCommandPool)c->pool))) pvkDestroyCommandPool(g_dev, (VkCommandPool)c->pool, NULL);
        c->cb = NULL; c->pool = NULL;
    }
}

int nvmtl_vk_cmd_abandon(nvk_cmdbuf *c)
{
    if (g_state != 1 || !c || !c->cb) return 0;
    g_cmd_abandoned++;
    nvmtl_cmd_retire(c);
    return 0;
}

static pthread_mutex_t nvmtl_submit_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
void (*nvmtl_pre_submit_hook)(void);
void (*nvmtl_pre_release_hook)(void *);
typedef struct { nvk_cmdbuf cb; unsigned begun, n, fills, copies, nhold; unsigned long long bytes; void *hold[4]; } nvmtl_prologue;
static __thread nvmtl_prologue *g_pre_cur;
static _Atomic unsigned long long g_pre_subs, g_pre_copies, g_pre_fills, g_pre_bytes, g_pre_fail;
static int nvmtl_prologue_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_PRESUBMIT_PROLOGUE"); on = !(e && e[0] == '0');
        nvlog("vk: pre-submit prologue %s (NVMTL_PRESUBMIT_PROLOGUE=%s)", on ? "ON - managed uploads and zero fills ride the submit they serve"
              : "OFF - every managed upload is its own submit, as before b78", e ? e : "unset");
    }
    return on;
}
int nvmtl_vk_pre_open(void)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || p->nhold >= sizeof p->hold / sizeof p->hold[0]) return 0;
    if (!p->begun) {
        if (nvmtl_vk_cmd_begin(NULL, &p->cb)) { g_pre_fail++; nvlog("vk: pre-submit prologue begin FAILED - this flush submits on its own"); return 0; }
        p->begun = 1;
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    return 1;
}
int nvmtl_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !src || !dst) return -1;
    if (!size) return 0;
    if (srcOff > src->size || size > src->size - srcOff || dstOff > dst->size || size > dst->size - dstOff) return -1;
    if (p->fills && !p->copies) {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(p->cb.cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    p->n++; p->copies++; p->bytes += size;
    return 0;
}
int nvmtl_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !b) return -1;
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    pvkCmdFillBuffer(p->cb.cb, (VkBuffer)b->buf, offset, size, word);
    p->n++; p->fills++; p->bytes += size;
    return 0;
}
void nvmtl_vk_pre_hold(void *retained)
{
    nvmtl_prologue *p = g_pre_cur;
    if (p && retained && p->nhold < sizeof p->hold / sizeof p->hold[0]) p->hold[p->nhold++] = retained;
}
static void nvmtl_pre_drop(nvmtl_prologue *p)
{
    for (unsigned i = 0; i < p->nhold; i++) if (p->hold[i] && nvmtl_pre_release_hook) nvmtl_pre_release_hook(p->hold[i]);
    p->nhold = 0;
}
struct nvmtl_inflight { nvk_cmdbuf *c; VkFence fence; nvmtl_prologue pre; uint64_t pt[8]; nvmtl_ss_receipt ssReceipt; };
nvmtl_inflight *nvmtl_vk_inflight_new(void) { return calloc(1, sizeof(nvmtl_inflight)); }
void nvmtl_vk_inflight_free(nvmtl_inflight *f) { free(f); }

/* The process's first backend failure. RADV reports VK_ERROR_DEVICE_LOST from vkQueueSubmit or vkWaitForFences;
   once that happens g_state is disabled and every later submit returns -2. Keeping the first VkResult and the
   stage here lets each command buffer handed that -2 report the real cause instead of a generic refusal. */
static nvmtl_cb_state g_vk_first_fault;
static void nvmtl_vk_note_fault(int fault, int vk_result, const char *stage)
{
    if (!nvmtl_cb_note_fault(&g_vk_first_fault, fault, vk_result, stage)) return;
    nvlog("vk: first backend failure retained: %s -> %s (VkResult %d)", stage,
          nvmtl_vk_result_name(vk_result), vk_result);
}
int nvmtl_vk_first_fault(int *vk_result, const char **stage)
{
    int recorded;
    nvmtl_cb_lock(&g_vk_first_fault);
    recorded = g_vk_first_fault.recorded;
    if (recorded) {
        if (vk_result) *vk_result = g_vk_first_fault.vk_result;
        if (stage) *stage = g_vk_first_fault.detail;
    }
    nvmtl_cb_unlock(&g_vk_first_fault);
    return recorded;
}
void nvmtl_ss_inflight_receipt(const nvmtl_inflight *f, nvmtl_ss_receipt *out)
{
    if (out) *out = f ? f->ssReceipt : (nvmtl_ss_receipt){0};
}
/* A targeted submit carries its exact identity into the submit call. The winsys declaration is established only
 * inside nvmtl_vk_submit_begin_at, immediately before QueueSubmit under the same mutex, and revoked on every exit
 * after that point. No earlier preparation step can leave a declaration behind for the next ordinary submit. */
void nvmtl_vk_gsub_nvk_stats(uint64_t *out, unsigned n)
{
    static void (*fn)(uint64_t *, unsigned); static int looked;
    if (!looked) { fn = g_lib ? (void (*)(uint64_t *, unsigned))dlsym(g_lib, "nvkmd_nvrm_gsub_stats") : NULL; looked = 1; }
    for (unsigned i = 0; i < n; i++) out[i] = 0;
    if (fn) fn(out, n); else if (n) out[0] = ~0ull;
}
static struct { const char *who; uint64_t n; uint64_t ns; } g_subwho[24];
static unsigned g_subwho_n;
static void nvmtl_subwho_note(const char *who, uint64_t ns)
{
    if (!who) who = "?";
    unsigned i = 0;
    for (; i < g_subwho_n; i++) if (g_subwho[i].who == who) break;
    if (i == g_subwho_n) {
        if (g_subwho_n >= 24) return;
        g_subwho[g_subwho_n].who = who; g_subwho[g_subwho_n].n = 0; g_subwho[g_subwho_n].ns = 0;
        i = g_subwho_n++;
    }
    g_subwho[i].n++; g_subwho[i].ns += ns;
    uint64_t total = 0;
    for (unsigned k = 0; k < g_subwho_n; k++) total += g_subwho[k].n;
    if ((total & 0xfff) == 0) {
        char line[1200]; size_t off = 0;
        for (unsigned k = 0; k < g_subwho_n && off < sizeof line - 90; k++) {
            int w = snprintf(line + off, sizeof line - off, "%s%s=%llu", off ? ", " : "",
                             g_subwho[k].who, (unsigned long long)g_subwho[k].n);
            if (w > 0) off += (size_t)w;
        }
        nvlog("vk: submit census over %llu submissions - %s", (unsigned long long)total, line);
    }
}
int nvmtl_vk_submit_wait_at(nvk_cmdbuf *c, const char *who)
{
    nvmtl_inflight f;
    const int r = nvmtl_vk_submit_begin_at(c, &f, 0, 0, 0, who);
    return r ? r : nvmtl_vk_submit_finish(&f);
}
int nvmtl_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f,
                             uint32_t targetSurfaceID, uint32_t targetPlane, uint32_t targetGeneration,
                             const char *who)
{
    nvmtl_subwho_note(who, 0);
    memset(f, 0, sizeof *f); f->c = c;
    uint64_t *const pt = f->pt;
    if (g_state != 1 || !c || !c->cb) {
        if (g_state != 1) {
            if (!nvmtl_cb_recorded(&g_vk_first_fault))
                nvmtl_vk_note_fault(NVMTL_CB_FAULT_LOST, 0, "backend disabled before command-buffer submission");
        } else {
            nvmtl_vk_note_fault(NVMTL_CB_FAULT_SUBMIT, 0, "command buffer is not recordable");
        }
        return -2;
    }
    if (c->encoding_error || nvmtl_counter_flush(c)) { nvmtl_cmd_retire(c); return -1; }
    VkCommandBuffer counter_reset = VK_NULL_HANDLE;
    if (nvmtl_counter_reset_finish(c, &counter_reset)) { nvmtl_cmd_retire(c); return -1; }
    c->timing.clock = nvmtl_clock_snapshot();
    c->timing.host_before_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (c->timing_pool && !c->in_rp)
        pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->timing_pool, 1);
    else c->timing.clock.valid = 0;
    pt[0] = nvmtl_perf_now();
    const int pro = nvmtl_prologue_on();
    if (!pro && nvmtl_pre_submit_hook) { const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0; }
    const uint64_t sA = nvmtl_perf_now();
    const uint32_t wseq = nvmtl_keep_on() ? nvmtl_wit_record(c) : 0;
    // With NVMTL_RP_LIGHT a pass no longer flushes its colour writes on exit, so the command buffer does it once here:
    // its pixels must be in memory by the fence, where the display copy and other processes read them with the CPU.
    // Without it a frame's last writes could still sit in the GPU's caches: typed characters missing from Spotlight
    // and Messages until the next keystroke, stale bands across the top of the panel (2026-10-22).
    if (nvmtl_rp_light() && !c->in_rp) {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                              0, 1, &mb, 0, NULL, 0, NULL);
    }
    VkResult result = pvkEndCommandBuffer(c->cb);
    const uint64_t sB = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_vk_note_fault(NVMTL_CB_FAULT_SUBMIT, result, "vkEndCommandBuffer"); nvmtl_cmd_retire(c); return -1; }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VkFence fence;
    result = pvkCreateFence(g_dev, &fci, NULL, &fence);
    const uint64_t sC = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_vk_note_fault(NVMTL_CB_FAULT_SUBMIT, result, "vkCreateFence"); nvmtl_cmd_retire(c); return -1; }
    nvmtl_prologue *const pre = &f->pre;
    pthread_mutex_lock(&nvmtl_submit_mutex);
    if (pro && nvmtl_pre_submit_hook) {
        nvmtl_prologue *const up = g_pre_cur; g_pre_cur = pre;
        const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0;
        g_pre_cur = up;
    }
    const uint64_t sD = nvmtl_perf_now();
    VkCommandBuffer cbs[3]; uint32_t ncb = 0;
    if (counter_reset) cbs[ncb++] = counter_reset;
    if (pre->begun) {
        VkResult pr = VK_SUCCESS;
        if (pre->n) {
            VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
            pvkCmdPipelineBarrier(pre->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            pr = pvkEndCommandBuffer(pre->cb.cb);
        }
        if (pre->n && pr == VK_SUCCESS) cbs[ncb++] = pre->cb.cb;
        else {
            if (pre->n) { g_pre_fail++; nvlog("vk: pre-submit prologue End -> %d - %u uploads/fills (%llu bytes) LOST, the GPU keeps the old bytes", pr, pre->n, pre->bytes); }
            nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre); pre->begun = 0;
        }
    }
    cbs[ncb++] = c->cb;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, ncb, cbs, 0, NULL };
    c->wseq = wseq;
    nvmtl_wit_control(wseq);
    const uint64_t sE = nvmtl_perf_now();
    if (pt[0]) { pt[1] = pt[0] + (sA - pt[0]) + (sD - sC); pt[2] = pt[1] + (sB - sA) + (sE - sD); pt[3] = pt[2] + (sC - sB); }
    // The target enters with THIS submit call. It is declared only now, after every preparation step has succeeded,
    // immediately before the final QueueSubmit and under the same mutex that captures the one-shot receipt. Every
    // exit below revokes it, so a zero kernel submit, preparation failure or QueueSubmit error cannot leak a target
    // into the next ordinary submit on this thread/connection.
    const uint64_t connection = nvmtl_ss_connection();
    const int targeted = connection && nvmtl_ss_declare_target && nvmtl_ss_clear_target && nvmtl_ss_submit_receipt &&
                         targetSurfaceID && targetGeneration && targetPlane == 0;
    if (targeted) nvmtl_ss_declare_target(connection, targetSurfaceID, targetPlane, targetGeneration);
    result = g_state == 1 ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;
    if (targeted) {
        if (result == VK_SUCCESS) {
            nvmtl_ss_submit_receipt(connection, &f->ssReceipt.surfaceID, &f->ssReceipt.plane,
                                    &f->ssReceipt.generation, &f->ssReceipt.seq);
            f->ssReceipt.connection = connection;
            f->ssReceipt.epoch = nvmtl_ss_epoch();
        }
        nvmtl_ss_clear_target(connection);
        if (result != VK_SUCCESS || !f->ssReceipt.seq || f->ssReceipt.surfaceID != targetSurfaceID ||
            f->ssReceipt.plane != targetPlane || f->ssReceipt.generation != targetGeneration)
            f->ssReceipt = (nvmtl_ss_receipt){0};
    }
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    pt[4] = nvmtl_perf_now();
    g_cmd_submitted++;
    if (result != VK_SUCCESS) {
        // Item 265 P0: VK_ERROR_DEVICE_LOST (the kernel's lost-generation / deviceLost answer) latches the device
        // lost for EVERY role; only a non-lost transient keeps the bounded compositor grace.
        const bool device_lost = (result == VK_ERROR_DEVICE_LOST);
        pthread_mutex_lock(&g_resil_lock);
        const nvmtl_loss_action_t act = device_lost ? nvmtl_vk_handle_device_lost_locked(NVMTL_REFUSE_DEVICE_LOST)
                                                    : nvmtl_vk_handle_loss_locked(false);
        pthread_mutex_unlock(&g_resil_lock);
        nvmtl_vk_note_fault(device_lost ? NVMTL_CB_FAULT_LOST : NVMTL_CB_FAULT_SUBMIT,
                            (int)result, "vkQueueSubmit");
        nvmtl_vk_log_cb_attrib("vkQueueSubmit", c, (int)result);
        if (!device_lost && act == NVMTL_LOSS_COMPOSITOR_RECOVER) {
            nvlog("vk: queue submit -> %d in compositor %s; failing command buffer cleanly without latching g_state=-1",
                  result, getprogname());
            return -2;
        }
        g_state = -1;
        nvlog(device_lost ? "vk: queue submit -> %d: device lost latched (no compositor grace); disabling backend and retaining uncertain in-flight resources"
                          : "vk: queue submit -> %d; disabling backend and retaining uncertain in-flight resources", result);
        return -2;
    }
    f->fence = fence;
    return 0;
}
int nvmtl_vk_submit_finish(nvmtl_inflight *f)
{
    nvk_cmdbuf *const c = f->c; const VkFence fence = f->fence; uint64_t *const pt = f->pt;
    nvmtl_prologue *const pre = &f->pre;
    const long budget_ms = nvmtl_gpu_wait_budget_ms();
    const char *me = getprogname();
    const int is_ws = me && strcmp(me, "WindowServer") == 0;
    static long env_give_up = -2;
    if (env_give_up == -2) { const char *e = getenv("NVMTL_GPU_WAIT_GIVE_UP_MS"); env_give_up = (e && *e) ? atol(e) : -1; }
    nvmtl_res2_wait_policy wp;
    nvmtl_res2_wait_policy_resolve(budget_ms, is_ws, env_give_up, &wp);
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    VkResult wr; long waited_ms = 0, said_ms = 0;
    // A fence that is late is a GPU that is busy, not a GPU that is gone. Giving up at the budget used to disable the
    // backend for the rest of the process; in WindowServer every later command buffer was then refused and CoreDisplay
    // aborted the session, which is what three Macs on macOS 26 reported as a crash. The wait now runs on past the
    // budget, in slices capped so a single driver call cannot outlast the userspace watchdog. In WindowServer the
    // total give-up is clamped below the 40 s watchdog (25 s) so waitUntilScheduled/waitUntilCompleted waiters are
    // released with a clean error instead of hanging until the watchdog kills WindowServer.
    for (;;) {
        const long slice_ms = wp.slice_ms;
        wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, (uint64_t)slice_ms * 1000 * 1000);
        waited_ms = (long)((clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000000ull);
        if (wr != VK_TIMEOUT) break;
        if (g_state != 1) break;
        if (waited_ms >= wp.give_up_ms) {
            nvlog("vk: fence still pending after %ld ms (give-up %ld ms) in %s with no error from the device; giving it up as lost", waited_ms, wp.give_up_ms, getprogname());
            {
                char detail[96];
                snprintf(detail, sizeof detail, "fence never signalled (waited %ld ms)", waited_ms);
                nvmtl_vk_note_fault(NVMTL_CB_FAULT_LOST, 0, detail);
            }
            break;
        }
        if (waited_ms >= budget_ms && waited_ms - said_ms >= budget_ms) {
            said_ms = waited_ms;
            nvlog("vk: fence still pending after %ld ms (budget %ld ms, give-up %ld ms) in %s - waiting on, the device has not reported a loss", waited_ms, budget_ms, wp.give_up_ms, getprogname());
        }
    }
    pt[5] = nvmtl_perf_now();
    atomic_fetch_add(&g_submit_wait_ns, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0);
    atomic_fetch_add(&g_submit_waits, 1);
    if (waited_ms > g_slow_submit_ms) {
        g_slow_submit_ms = waited_ms;
        if (waited_ms >= 1000)
            nvlog("vk: slowest submit so far %ld ms (budget %ld ms) - this is the wait the old 5 s watchdog called a dead device", waited_ms, budget_ms);
    }
    if (wr != VK_SUCCESS || g_state != 1) {
        // Item 265 P0: VK_ERROR_DEVICE_LOST is the kernel's honest answer for a lost generation / latched
        // deviceLost: fail closed for every role (no 6 x 25 s compositor grace loop). VK_TIMEOUT (our own give-up
        // without a device-loss answer) and the witness-miss path below keep the bounded compositor grace: after
        // the P0 fix those only occur when the queue was proven alive again by the kernel's liveness probe.
        const bool device_lost = (wr == VK_ERROR_DEVICE_LOST) || (g_state != 1);
        const bool transient = (wr == VK_TIMEOUT);
        pthread_mutex_lock(&g_resil_lock);
        const nvmtl_loss_action_t act = (g_state == 1)
            ? (device_lost ? nvmtl_vk_handle_device_lost_locked(NVMTL_REFUSE_DEVICE_LOST)
                           : nvmtl_vk_handle_loss_locked(transient))
            : NVMTL_LOSS_DISABLE_BACKEND;
        pthread_mutex_unlock(&g_resil_lock);
        if (wr != VK_SUCCESS && wr != VK_TIMEOUT)
            nvmtl_vk_note_fault(wr == VK_ERROR_DEVICE_LOST ? NVMTL_CB_FAULT_LOST : NVMTL_CB_FAULT_WAIT,
                                (int)wr, "vkWaitForFences");
        else if (!nvmtl_cb_recorded(&g_vk_first_fault))
            nvmtl_vk_note_fault(wr == VK_TIMEOUT ? NVMTL_CB_FAULT_TIMEOUT : NVMTL_CB_FAULT_LOST, 0,
                                wr == VK_TIMEOUT
                                ? "fence timed out without a device error" : "backend disabled while waiting for a fence");
        nvmtl_vk_log_cb_attrib(wr == VK_ERROR_DEVICE_LOST ? "vkWaitForFences DEVICE_LOST" : "vkWaitForFences", c,
                               (int)wr);
        if (act == NVMTL_LOSS_COMPOSITOR_RECOVER) {
            nvlog("vk: fence wait -> %d after %ld ms in compositor %s; failing command buffer cleanly without latching g_state=-1",
                  wr, waited_ms, getprogname());
            return -2;
        }
        g_state = -1;
        nvlog("vk: fence wait -> %d after %ld ms (budget %ld ms); the device is lost, disabling backend without retiring in-flight resources", wr, waited_ms, budget_ms);
        return -2;
    }
    if (c->wseq && c->wseq != NVMTL_WSEQ_BLIND) {
        if (nvmtl_keep_verdict(c->wseq) < 0) {
            // Item 265 P1: first-failure attribution BEFORE the backend latches (process/pid, queue, last bound
            // pipeline kind/shape hash/shader count, bound IOSurface IDs) — bounded, no heap.
            nvmtl_vk_log_cb_attrib("completion witness missing", c, 0);
            pthread_mutex_lock(&g_resil_lock);
            const nvmtl_loss_action_t act = nvmtl_vk_handle_loss_locked(true);
            pthread_mutex_unlock(&g_resil_lock);
            nvmtl_vk_note_fault(NVMTL_CB_FAULT_LOST, 0, "completion witness missing");
            if (act == NVMTL_LOSS_COMPOSITOR_RECOVER) {
                nvlog("vk: completion witness missing in compositor %s; failing command buffer cleanly without latching g_state=-1",
                      getprogname());
                return -2;
            }
            g_state = -1;
            nvlog("vk: completion witness missing; disabling backend and retaining all in-flight resources");
            return -2;
        }
        c->wseq = 0;
    }
    pthread_mutex_lock(&g_resil_lock);
    if (g_resil.initialized) nvmtl_ctx_resilience_on_vk_success(&g_resil);
    pthread_mutex_unlock(&g_resil_lock);
    c->timing.host_after_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (c->timing_pool && c->timing.clock.valid) {
        uint64_t pair[4] = {0};
        VkResult qr = pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->timing_pool, 0, 2,
            sizeof pair, pair, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (qr == VK_SUCCESS && pair[1] && pair[3]) {
            c->timing.start_tick = pair[0]; c->timing.end_tick = pair[2]; c->timing.valid = 1;
            double a, b;
            if (nvmtl_vk_interval_seconds(&c->timing, &a, &b)) c->timing.valid = 0;
        }
    }
    if (c->pt_pool && c->pt_n) {
        uint64_t r[256] = {0}; const unsigned n = c->pt_n;
        if (pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->pt_pool, 0, 2 * n, sizeof(uint64_t) * 2 * n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            static FILE *pf; if (!pf) { char fp[512]; const char *td = getenv("TMPDIR"); snprintf(fp, sizeof fp, "%s/nvmtl-passtime-%d.log", td && *td ? td : "/tmp", (int)getpid()); pf = fopen(fp, "a"); }
            const double us = g_lim.timestampPeriod / 1000.0; const uint64_t mask = g_timestamp_bits >= 64 ? ~0ull : ((1ull << g_timestamp_bits) - 1);
            const uint64_t seq = ++g_pt_seq;
            for (unsigned i = 0; pf && i < n; i++) {
                const double gpu = (double)((r[2 * i + 1] - r[2 * i]) & mask) * us;
                const double gap = i ? (double)((r[2 * i] - r[2 * i - 1]) & mask) * us : 0.0;
                fprintf(pf, "cb %llu pass %u %ux%u fmt %u gpu_us %.1f gap_us %.1f fs %08x %08x %08x %08x\n", (unsigned long long)seq, i, c->pt_w[i], c->pt_h[i], c->pt_f[i], gpu, gap,
                        c->pt_fs[i][0], c->pt_fs[i][1], c->pt_fs[i][2], c->pt_fs[i][3]);
            }
            if (pf) fflush(pf);
        }
        pvkDestroyQueryPool(g_dev, (VkQueryPool)c->pt_pool, NULL); c->pt_pool = NULL; c->pt_n = 0;
    }
    pvkDestroyFence(g_dev, fence, NULL);
    if (c->nsets > g_peak_sets) { g_peak_sets = c->nsets; nvlog("vk: commit high-water: %u descriptor sets = %u draws in one command buffer (%u pools open)", c->nsets, c->nsets / 2, g_ndescPools); }
    if (c->nfb > g_peak_fbs) g_peak_fbs = c->nfb;
    if (c->skipped) nvlog("vk: commit with %u draws/dispatches SKIPPED (no descriptor set could be allocated)", c->skipped);
    const unsigned perf_sets = c->nsets;
    pt[6] = nvmtl_perf_now();
    if (pre->begun) {
        pre->cb.wseq = c->wseq; nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre);
        const unsigned long long k = g_pre_subs++; g_pre_copies += pre->copies; g_pre_fills += pre->fills; g_pre_bytes += pre->bytes;
        if (!k || ((k + 1) & 0xFFF) == 0)
            nvlog("vk: pre-submit prologue census: %llu submits carried %llu managed uploads + %llu zero fills (%llu KB) - each WAS its own submit; %llu prologues failed",
                  k + 1, (unsigned long long)g_pre_copies, (unsigned long long)g_pre_fills, (unsigned long long)(g_pre_bytes >> 10), (unsigned long long)g_pre_fail);
    }
    nvmtl_cmd_retire(c);
    pt[7] = nvmtl_perf_now();
    nvmtl_perf_submit(perf_sets, pt);
    return 0;
}

static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b);
void nvmtl_vk_buffer_destroy(nvk_buffer *b)
{
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b ? b->size : 0;
    nvmtl_vk_buffer_destroy_body(b);
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}
static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    g_buf_gone++;
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->pool) pool_buffer_release(b);
    if (!b->placed && !b->imported && b->mem && b->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem); b->map = NULL; }
    if (b->bar1) g_bar1_bytes -= b->alloc;
    const nvmtl_ss_grant sharedGrant = b->sharedGrant;
    if (!b->placed && b->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc; }
    /* The VkDeviceMemory above wrapped a selector-23 canonical Shared Bo (Mesa skipped BO_FREE for it). Retire
     * that exact grant, with the registration that exported it, never through BOFREE. */
    if (sharedGrant.bo) (void)nvmtl_surf_share_retire_grant(&sharedGrant);
    memset(b, 0, sizeof *b);
}

void nvmtl_vk_buffer_retire(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    if (!bpark_on() || b->pool || b->placed || b->imported || b->moff || !b->mem || !b->alloc || b->alloc > NVMTL_BUFPARK_MAX1) {
        nvmtl_vk_buffer_destroy(b); return; }
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b->size;
    nvk_buffer ev[NVMTL_BUFPARK_N + 1]; unsigned nev = 0;
    pthread_mutex_lock(&g_bpark_lock);
    while (g_bpark_n && (g_bpark_n >= NVMTL_BUFPARK_N || g_bpark_bytes + b->alloc > NVMTL_BUFPARK_BYTES)) {
        ev[nev++] = g_bpark[0]; g_bpark_bytes -= g_bpark[0].alloc;
        memmove(&g_bpark[0], &g_bpark[1], (g_bpark_n - 1) * sizeof g_bpark[0]); g_bpark_n--; }
    g_bpark[g_bpark_n++] = *b; g_bpark_bytes += b->alloc;
    pthread_mutex_unlock(&g_bpark_lock);
    g_buf_gone++;
    memset(b, 0, sizeof *b);
    for (unsigned k = 0; k < nev; k++) bpark_free(&ev[k]);
    if (nev) atomic_fetch_add(&g_bpark_evicted, nev);
    atomic_fetch_add(&g_bpark_parked, 1); bpark_census("park");
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}

void nvmtl_vk_image_destroy(nvk_image *i)
{
    if (g_state != 1 || !i || !i->img) return;
    nvmtl_vk_image_upload_barrier(i);   // an async upload must finish before we free this image's memory (#96)
    g_img_gone++;
    if (i->storage_view) pvkDestroyImageView(g_dev, (VkImageView)i->storage_view, NULL);
    if (i->view) pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL);
    pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    if (!i->placed && i->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); g_alloc_bytes -= i->alloc; if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; }    }
    memset(i, 0, sizeof *i);
}

static uint64_t g_res1_off, g_res1_on, g_res1_refused, g_res1_off_b, g_res1_on_b;
void nvmtl_vk_res1_stats(uint64_t out[6]) { out[0] = g_res1_off; out[1] = g_res1_on; out[2] = g_res1_refused;
    out[3] = g_res1_off_b >> 20; out[4] = g_res1_on_b >> 20; out[5] = g_res1_calls; }
int nvmtl_vk_image_reback(nvk_image *i, int to_sysmem, int a8)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vpair || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    if (!to_sysmem && nvmtl_phoenix_color_gtt(i->fmt, i->mtl_type)) return 1;
    nvmtl_vk_image_upload_barrier(i);   // migrating the image recreates its memory: drain a pending upload first
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, i->mips ? i->mips : 1, t == 7 ? 1 : i->layers, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); g_res1_refused++; return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); if (!to_sysmem) g_res1_refused++; return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, viewType,
        (VkFormat)i->fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, i->mips ? i->mips : 1, 0, t == 7 ? 1 : i->layers } };
    if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    if (i->storage_view) pvkDestroyImageView(g_dev, (VkImageView)i->storage_view, NULL);
    if (i->view) pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL);
    pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    if (i->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); g_alloc_bytes -= i->alloc; if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; }    }
    uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
    g_alloc_bytes += mr.size;
    if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res1_off++; g_res1_off_b += i->alloc; }
    else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res1_on++; g_res1_on_b += mr.size; }
    i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

static uint64_t g_res2_off, g_res2_on, g_res2_off_b, g_res2_on_b, g_res2_fail;
void nvmtl_vk_res2_stats(uint64_t out[5]) { out[0] = g_res2_off; out[1] = g_res2_on; out[2] = g_res2_off_b >> 20; out[3] = g_res2_on_b >> 20; out[4] = g_res2_fail; }
int nvmtl_vk_vram_room(uint64_t want) { g_budget_stale = 1; return !nvmtl_vk_vram_wall0(want, NULL, NULL, NULL, NULL); }
uint64_t nvmtl_vk_vram_free_now(void) { uint64_t f = 0; g_budget_stale = 1; (void)nvmtl_vk_vram_wall0(0, &f, NULL, NULL, NULL); return f; }
uint64_t nvmtl_vk_vram_headroom(void) { return nvmtl_res2_guard_headroom(NVMTL_VRAM_HEADROOM, nvmtl_vk_vram_bytes()); }
/* Item 210: pressure-pass target clamped to the card's usable ceiling.  On a
 * 512 MB card the old raw headroom+margin+want produced a 1292 MB target. */
uint64_t nvmtl_vk_pressure_target(uint64_t want, uint64_t margin)
{
    nvmtl_res2_accounting_out acct;
    nvmtl_vk_vram_account(want, &acct);
    return nvmtl_res2_guard_pressure_target(&acct, margin, want);
}
void nvmtl_vk_bindless_rewrite(uint32_t slot, void *view)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS || !view) return;
    pthread_mutex_lock(&g_heap_lock); nvmtl_heap_write_locked(slot, view); pthread_mutex_unlock(&g_heap_lock);
}
void nvmtl_vk_image_free_backing(nvk_image *o)
{
    if (g_state != 1 || !o || !o->img) return;
    if (o->storage_view) pvkDestroyImageView(g_dev, (VkImageView)o->storage_view, NULL);
    if (o->view) pvkDestroyImageView(g_dev, (VkImageView)o->view, NULL);
    pvkDestroyImage(g_dev, (VkImage)o->img, NULL);
    if (o->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)o->mem, NULL); g_alloc_bytes -= o->alloc; if (o->sysmem) { g_sys_bytes -= o->alloc; g_sys_align -= (o->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= o->alloc; g_img_align -= (o->alloc + 65535ull) & ~65535ull; }    }
    memset(o, 0, sizeof *o);
}
static __thread nvk_cmdbuf t_mig_cb; static __thread nvk_cmdbuf *t_mig_batch; static __thread unsigned t_mig_n;
int nvmtl_vk_mig_batch_begin(void)
{
    if (t_mig_batch) return 0;
    if (nvmtl_vk_cmd_begin(NULL, &t_mig_cb)) return -1;
    t_mig_batch = &t_mig_cb; t_mig_n = 0; return 0;
}
int nvmtl_vk_mig_batch_end(void)
{
    nvk_cmdbuf *c = t_mig_batch; if (!c) return 0;
    t_mig_batch = NULL;
    if (!t_mig_n) { nvmtl_vk_cmd_abandon(c); return 0; }
    const unsigned n = t_mig_n; t_mig_n = 0;
    const int r = nvmtl_vk_submit_wait(c);
    if (r) nvlog("residency (res2): evict-batch of %u copies FAILED to complete (%d) - those textures now read undefined contents", n, r);
    return r;
}
int nvmtl_vk_image_migrate(nvk_image *i, int to_sysmem, int a8, nvk_image *old_out)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vpair || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    if (!to_sysmem && nvmtl_phoenix_color_gtt(i->fmt, i->mtl_type)) return 1;
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type, mips = i->mips ? i->mips : 1, nl = t == 7 ? 1 : (i->layers ? i->layers : 1);
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, mips, nl, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) goto fail;
    { VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                  : (VkComponentMapping){ 0, 0, 0, 0 };
      VkImageViewType vt = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                         : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
      VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, vt, (VkFormat)i->fmt, swz,
                                    { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl } };
      if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) goto fail; }
    const VkImageLayout was = (VkImageLayout)i->layout;
    if (was != VK_IMAGE_LAYOUT_UNDEFINED) {
        nvk_cmdbuf c0, *cp = t_mig_batch; if (!cp) { if (nvmtl_vk_cmd_begin(NULL, &c0)) goto fail; cp = &c0; }
        const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl };
        VkImageMemoryBarrier b[2] = {
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              was, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)i->img, rr },
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr } };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, b);
        VkImageCopy reg[16]; const uint32_t nm = mips > 16 ? 16 : mips;
        for (uint32_t m = 0; m < nm; m++) {
            const uint32_t w = i->w >> m ? i->w >> m : 1, h = i->h >> m ? i->h >> m : 1, d = t == 7 ? (i->layers >> m ? i->layers >> m : 1) : 1;
            reg[m] = (VkImageCopy){ { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { w, h, d } };
        }
        pvkCmdCopyImage(cp->cb, (VkImage)i->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nm, reg);
        VkImageMemoryBarrier a = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, was,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &a);
        if (cp == &c0) { if (nvmtl_vk_submit_wait(&c0)) goto fail; }
        else t_mig_n++;
    }
    *old_out = *i;
    { uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
      g_alloc_bytes += mr.size;
      if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res2_off++; g_res2_off_b += i->alloc; }
      else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res2_on++; g_res2_on_b += mr.size; } }
    i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = (uint32_t)was;
    return 0;
fail:
    if (view) pvkDestroyImageView(g_dev, view, NULL);
    pvkDestroyImage(g_dev, img, NULL);
    pvkFreeMemory(g_dev, mem, NULL);
    g_res2_fail++;
    return -1;
}

int nvmtl_vk_buffer_migrate(nvk_buffer *b, int to_sysmem)
{
    if (g_state != 1 || !b || !b->sparse || !b->buf || !b->mem) return -1;
    if (!to_sysmem == !b->sysmem) return 1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)b->buf, &mr);
    int mt;
    if (to_sysmem) mt = nvmtl_vk_sysmem_type(mr.memoryTypeBits);
    else { if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) return 1; mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); }
    if (mt < 0) return -1;
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, (uint32_t)mt };
    VkDeviceMemory nm = VK_NULL_HANDLE;
    if (pvkAllocateMemory(g_dev, &mai, NULL, &nm) != VK_SUCCESS) return to_sysmem ? -1 : 1;
    VkBufferCreateInfo tci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, mr.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer tmp = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &tci, NULL, &tmp) != VK_SUCCESS) { pvkFreeMemory(g_dev, nm, NULL); return -1; }
    if (pvkBindBufferMemory(g_dev, tmp, nm, 0) != VK_SUCCESS) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
    { nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(NULL, &c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
      VkMemoryBarrier pre = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
      VkBufferCopy bc = { 0, 0, b->size < mr.size ? b->size : mr.size };
      pvkCmdCopyBuffer(c.cb, (VkBuffer)b->buf, tmp, 1, &bc);
      VkMemoryBarrier post = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &post, 0, NULL, 0, NULL);
      if (nvmtl_vk_submit_wait(&c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; } }
    pvkDestroyBuffer(g_dev, tmp, NULL);
    if (nvmtl_vk_sparse_bind((VkBuffer)b->buf, 1, nm, mr.size)) {
        if (nvmtl_vk_sparse_bind((VkBuffer)b->buf, 0, (VkDeviceMemory)b->mem, mr.size))
            nvlog("residency (res3): a %llu MB buffer is LEFT WITHOUT BACKING (rebind and restore both refused) - its GPU address will fault",
                  (unsigned long long)(mr.size >> 20));
        pvkFreeMemory(g_dev, nm, NULL);
        return -1;
    }
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL);
    g_alloc_bytes -= b->alloc; g_alloc_bytes += mr.size;
    if (to_sysmem) { g_res3_off++; g_res3_off_b += b->alloc; }
    else { nvmtl_vk_budget_charge(mr.size); g_res3_on++; g_res3_on_b += mr.size; }
    b->mem = nm; b->alloc = mr.size; b->sysmem = to_sysmem ? 1 : 0;
    return 0;
}

void nvmtl_vk_queue_destroy(nvk_queue *q)
{
    if (g_state != 1 || !q) return;
    nvmtl_vk_buffer_destroy(&q->stage);
    if (q->pool) pvkDestroyCommandPool(g_dev, (VkCommandPool)q->pool, NULL);
    memset(q, 0, sizeof *q);
}

size_t nvmtl_vk_allocated_bytes(void) { return g_alloc_bytes; }

/* One reusable staging buffer per thread for surface uploads, instead of a new one per upload (community patch #96).
 * The upload itself stays synchronous: #96 also deferred the fence wait to overlap uploads, but
 * nvmtl_vk_image_destroy() frees an image and its memory at once, so an app that uploads a surface and frees it
 * (IOSurface-backed textures do) would leave the GPU copying into freed memory. A thread keeps at most
 * nvmtl_upstage_keep() bytes between uploads; a larger one-off upload frees its buffer afterwards. WindowServer keeps a 4K
 * BGRA frame's worth (32 MiB); every other process 4 MiB, since each thread's kept buffer is wired memory (10-26). */
static size_t nvmtl_upstage_keep(void)
{
    static size_t keep;
    if (!keep) keep = (getprogname() && !strcmp(getprogname(), "WindowServer")) ? (32u << 20) : (4u << 20);
    return keep;
}
typedef struct { nvk_buffer buf; nvk_cmdbuf cb; } nvmtl_upstage;
static pthread_key_t g_upstage_key; static pthread_once_t g_upstage_once = PTHREAD_ONCE_INIT;
static void nvmtl_upstage_free(void *p)
{
    nvmtl_upstage *st = p;
    if (!st) return;
    if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
    free(st);
}
static void nvmtl_upstage_key_make(void)
{
    if (pthread_key_create(&g_upstage_key, nvmtl_upstage_free)) nvlog("stage: pthread_key_create FAILED");
}
static nvmtl_upstage *nvmtl_upstage_get(size_t size)
{
    pthread_once(&g_upstage_once, nvmtl_upstage_key_make);
    nvmtl_upstage *st = pthread_getspecific(g_upstage_key);
    if (!st) {
        st = calloc(1, sizeof *st);
        if (!st) return NULL;
        if (pthread_setspecific(g_upstage_key, st)) { free(st); return NULL; }
    }
    if (!st->buf.buf || st->buf.size < size) {
        if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
        memset(&st->buf, 0, sizeof st->buf);
        if (nvmtl_vk_buffer_create(size, 1, &st->buf)) { memset(&st->buf, 0, sizeof st->buf); return NULL; }
    }
    return st;
}

// Streaming loads avoid serial PCIe reads from write-combining IOSurface pages.
// Ordinary memory, unaligned sources, short rows, and other CPUs retain memcpy.
#if defined(__x86_64__)
#include <immintrin.h>
__attribute__((target("sse4.1")))
static void nvmtl_copy_surface_stream(void *dst, const void *src, size_t n)
{
    const __m128i *s = (const __m128i *)src;
    char *d = (char *)dst;
    const size_t blocks = n / 64;
    _mm_mfence();
    for (size_t i = 0; i < blocks; i++, s += 4, d += 64) {
        const __m128i a = _mm_stream_load_si128((__m128i *)s);
        const __m128i b = _mm_stream_load_si128((__m128i *)s + 1);
        const __m128i c = _mm_stream_load_si128((__m128i *)s + 2);
        const __m128i e = _mm_stream_load_si128((__m128i *)s + 3);
        _mm_storeu_si128((__m128i *)d, a);
        _mm_storeu_si128((__m128i *)(d + 16), b);
        _mm_storeu_si128((__m128i *)(d + 32), c);
        _mm_storeu_si128((__m128i *)(d + 48), e);
    }
    _mm_mfence();
    memcpy(d, s, n - blocks * 64);
}
#endif
static void nvmtl_copy_from_surface(void *dst, const void *src, size_t n)
{
#if defined(__x86_64__)
    if (n >= 4096 && !((uintptr_t)src & 15) && __builtin_cpu_supports("sse4.1")) {
        nvmtl_copy_surface_stream(dst, src, n); return;
    }
#endif
    memcpy(dst, src, n);
}

static inline int nvmtl_vk_reject_multisample_copy(const nvk_image *img, const char *who)
{
    if (!img) return -1;
    if (img->samples > 1) {
        nvlog("%s: multisampled image (%u samples) cannot be copied to/from a buffer — REFUSED", who, img->samples);
        return -1;
    }
    return 0;
}

int nvmtl_vk_image_write(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes)
{
    if (nvmtl_vk_reject_multisample_copy(img, "image_write")) return -1;
    nvmtl_vk_image_upload_barrier(img);
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(img->w, img->bw), rows = nvmtl_blocks(img->h, img->bh);
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t tight = (size_t)cols * bpp;
    nvmtl_upstage *sl = nvmtl_upstage_get(tight * (size_t)rows);
    if (!sl) return -1;
    uint8_t *dst = (uint8_t *)sl->buf.map;
    if (row_bytes == tight) nvmtl_copy_from_surface(dst, src, tight * (size_t)rows);   /* a 4K surface is 2160 rows of 15 KB: one pass, not 2160 calls */
    else for (uint32_t y = 0; y < rows; y++)
        nvmtl_copy_from_surface(dst + (size_t)y * tight, (const uint8_t *)src + (size_t)y * row_bytes, tight);
    nvk_cmdbuf *const c = &sl->cb;
    if (nvmtl_vk_cmd_begin(q, c)) return -1;
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)sl->buf.buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier toRead = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &toRead);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const int rc = nvmtl_vk_submit_wait_at(c, "surface upload");
    if (sl->buf.size > nvmtl_upstage_keep()) { nvmtl_vk_buffer_destroy(&sl->buf); memset(&sl->buf, 0, sizeof sl->buf); }
    return rc;
}

int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer(&c, src, srcOff, dst, dstOff, size)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    const int k0 = g_perf_kind; g_perf_kind |= 2;
    const int r = nvmtl_vk_submit_wait(&c);
    g_perf_kind = k0;
    nvmtl_perf_note(NVP_COPY, t0, size);
    return r;
}

int nvmtl_vk_image_read(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes)
{
    if (nvmtl_vk_reject_multisample_copy(img, "image_read")) return -1;
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(img->w, img->bw), rows = nvmtl_blocks(img->h, img->bh);
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_read: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    // SurfaceOut also reads images last used as sampled/storage images or blit
    // destinations. A completed fence does not change their image layout or
    // provide the transfer-read dependency. Transition the copied subresource.
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        (VkImageLayout)img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &toSrc);
    img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage.buf, 1, &bic);
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t y = 0; y < rows; y++) memcpy((uint8_t *)dst + y * row_bytes, src + (size_t)y * cols * bpp, (size_t)cols * bpp);
    return 0;
}

// Copy a private image to or from an IOSurface whose own pages are imported as hb, row_bytes apart: the GPU moves the
// pixels and the CPU copies nothing. RADV makes no linear image over a row that is not a multiple of 256 bytes, so an
// OpenGL surface (rows of width x 4 bytes) got a private image that surface-in and surface-out copied through a staging
// buffer with memcpy: 2 x 14 MB a frame at 2400x1500, ~13 ms, and 3D OpenGL apps such as Chess stuck near 60 fps or
// below (10-23). Uncompressed formats with whole texels per row only; the caller keeps the copying path otherwise.
// Also a buffer texture whose rows RADV will not alias (newTextureWithDescriptor:offset:bytesPerRow:) is filled from
// its buffer this way, from offset.
int nvmtl_vk_image_host_xfer(nvk_queue *q, nvk_image *img, nvk_buffer *hb, size_t offset, size_t row_bytes, int to_image)
{
    if (nvmtl_vk_reject_multisample_copy(img, "image_host_xfer")) return -1;
    const size_t bpp = img->bpp ? img->bpp : 4;
    if (img->bw > 1 || img->bh > 1 || row_bytes % bpp || row_bytes / bpp < img->w || offset % 4 || offset % bpp
        || offset > hb->size || row_bytes * (img->h - 1) + (size_t)img->w * bpp > hb->size - offset) return -1;
    nvmtl_vk_image_upload_barrier(img);   // both overwrite and readback must finish any pending async upload first
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkBufferImageCopy bic = { offset, (uint32_t)(row_bytes / bpp), 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    if (to_image) {
        VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
        pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
        pvkCmdCopyBufferToImage(c.cb, (VkBuffer)hb->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        VkImageMemoryBarrier toRead = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
        pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &toRead);
        img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            (VkImageLayout)img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
        pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
        img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        pvkCmdCopyImageToBuffer(c.cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)hb->buf, 1, &bic);
        VkMemoryBarrier toHost = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
        pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, NULL, 0, NULL);
    }
    return nvmtl_vk_submit_wait(&c);
}

static void img_to(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to,
                   VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS)
{
    if ((VkImageLayout)img->layout == to) return;
    VkImageSubresourceRange r = { nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, img->layers ? img->layers : 1 };
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, srcA, dstA,
        (VkImageLayout)img->layout, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
    nvmtl_sample_pattern pattern = c->sample_pattern;
    VkSampleLocationEXT positions[8]; VkSampleLocationsInfoEXT locations;
    if (g_sample_locations && img->samples > 1 && (r.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        if (pattern.count != img->samples) nvmtl_sample_default(img->samples, &pattern);
        locations = nvmtl_sample_info(&pattern, positions);

        b.pNext = &locations;
    }
    pvkCmdPipelineBarrier(c->cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}

static void nvmtl_private_depth_layout(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to)
{
    VkSampleLocationEXT positions[8]; nvmtl_sample_pattern pattern;
    if (nvmtl_sample_default(img->samples ? img->samples : 1, &pattern)) return;
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, positions);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, &locations,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        (VkImage)img->img, {nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, img->layers ? img->layers : 1} };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}
int nvmtl_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage)
{
    if (!NVMTL_CMD_CB_READY(c) || !img || c->in_rp) return -1;
    const VkImageLayout to = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (g_sample_locations && img->samples > 1 && (nvmtl_barrier_aspect(img) & VK_IMAGE_ASPECT_DEPTH_BIT))
        nvmtl_private_depth_layout(c, img, to);
    else img_to(c, img, to, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT | (storage ? VK_ACCESS_SHADER_WRITE_BIT : 0),
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
    return 0;
}

// Asynchronous texture upload (NVMTL_ASYNC_TEX_UPLOAD, default OFF). replaceRegion otherwise submits a copy
// and drains the GPU before returning, so a GL app that uploads many textures per frame stalls once per
// upload. With the flag on, a region upload gets its OWN staging buffer and command buffer, is submitted
// without waiting, and its handle is kept on the image (nvk_image.up_token). The handle is finished (fence
// waited, staging freed) before anything overwrites, reads back or frees that image's memory -- see
// plugin/nvmtl_tex_upload.h for the invariants (unit-tested in tools/test_tex_upload.c). An earlier attempt
// (community PR #96) deferred the wait without this lifetime guard and corrupted IOSurface textures that are
// uploaded then destroyed; the guard below is what makes it safe, and it is a no-op on the synchronous path
// because up_token is only ever set here.
static int nvmtl_async_tex_upload(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_ASYNC_TEX_UPLOAD");
        on = e && e[0] == '1';
        nvlog("vk: async texture upload %s (NVMTL_ASYNC_TEX_UPLOAD)", on ? "ON" : "OFF (default)");
    }
    return on;
}

#define NVMTL_UPRING_BYTES (16u << 20)
#define NVMTL_UPRING_MAX1  (8u << 20)
typedef struct {
    nvmtl_inflight infl;
    nvk_buffer     stage;
    nvk_cmdbuf     cb;
    nvk_image     *img;
    size_t         ring_off;
    uint32_t       ring_slot;
    uint64_t       ring_seq;
    int            from_ring;
    int            finished;
    int            refs;
} nvmtl_asyncup;
static pthread_mutex_t g_asyncup_mutex = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_upring_buf;
static nvmtl_upring g_upring;
static int g_upring_ready;

static int nvmtl_upring_ensure_locked(void)
{
    if (g_upring_ready > 0) return 0;
    if (g_upring_ready < 0) return -1;
    nvk_buffer b = {0};
    if (nvmtl_vk_buffer_create(NVMTL_UPRING_BYTES, 1, &b) || !b.buf || !b.map) {
        g_upring_ready = -1;
        nvlog("vk: async upload staging ring (%u MiB) creation FAILED - falling back to sync", NVMTL_UPRING_BYTES >> 20);
        return -1;
    }
    g_upring_buf = b;
    nvmtl_upring_init(&g_upring, b.size);
    g_upring_ready = 1;
    nvlog("vk: async upload staging ring ready (%u MiB, %u slots)", NVMTL_UPRING_BYTES >> 20, NVMTL_UPRING_MAX_SLOTS);
    return 0;
}

static void nvmtl_asyncup_release(nvmtl_asyncup *au)
{
    if (!au) return;
    int free_now = 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    if (--au->refs <= 0) free_now = 1;
    pthread_mutex_unlock(&g_asyncup_mutex);
    if (free_now) free(au);
}

static void nvmtl_asyncup_complete_locked_or_free(nvmtl_asyncup *au)
{
    if (!au) return;
    int should_finish = 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    if (!au->finished) {
        au->finished = 1;
        should_finish = 1;
        if (au->img && au->img->up_token == (uint64_t)(uintptr_t)au) {
            au->img->up_token = 0;
            au->refs--;
        }
        au->img = NULL;
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
    if (should_finish) {
        if (au->infl.fence) nvmtl_vk_submit_finish(&au->infl);
        if (au->from_ring) {
            pthread_mutex_lock(&g_asyncup_mutex);
            nvmtl_upring_mark_done(&g_upring, au->ring_slot, au->ring_seq);
            au->refs--;
            pthread_mutex_unlock(&g_asyncup_mutex);
        } else if (au->stage.buf) {
            nvmtl_vk_buffer_destroy(&au->stage);
        }
    }
    nvmtl_asyncup_release(au);
}

static void nvmtl_upring_reap_done(void)
{
    for (;;) {
        nvmtl_asyncup *oldest = NULL;
        pthread_mutex_lock(&g_asyncup_mutex);
        uint32_t slot = 0; uint64_t seq = 0, tag = 0;
        if (g_upring_ready > 0 && nvmtl_upring_oldest_active(&g_upring, &slot, &seq, &tag) && tag) {
            nvmtl_asyncup *cand = (nvmtl_asyncup *)(uintptr_t)tag;
            if (!cand->finished && cand->infl.fence && pvkWaitForFences(g_dev, 1, &cand->infl.fence, VK_TRUE, 0) == VK_SUCCESS) {
                cand->refs++;
                oldest = cand;
            }
        }
        pthread_mutex_unlock(&g_asyncup_mutex);
        if (!oldest) break;
        nvmtl_asyncup_complete_locked_or_free(oldest);
    }
}

static int nvmtl_upring_alloc_slot(size_t bytes, nvmtl_asyncup *au)
{
    if (bytes > NVMTL_UPRING_MAX1) return -1;
    nvmtl_upring_reap_done();
    for (;;) {
        nvmtl_asyncup *oldest = NULL;
        int need_retry = 0;
        pthread_mutex_lock(&g_asyncup_mutex);
        if (nvmtl_upring_ensure_locked() != 0) {
            pthread_mutex_unlock(&g_asyncup_mutex);
            return -1;
        }
        uint32_t slot = 0; size_t off = 0; uint64_t seq = 0;
        if (nvmtl_upring_try_alloc(&g_upring, bytes, (uint64_t)(uintptr_t)au, &slot, &off, &seq) == 0) {
            au->from_ring = 1;
            au->ring_slot = slot;
            au->ring_off = off;
            au->ring_seq = seq;
            au->refs++;
            pthread_mutex_unlock(&g_asyncup_mutex);
            return 0;
        }
        uint64_t tag = 0;
        if (nvmtl_upring_oldest_active(&g_upring, &slot, &seq, &tag) && tag) {
            nvmtl_asyncup *cand = (nvmtl_asyncup *)(uintptr_t)tag;
            if (cand->infl.fence && !cand->finished) {
                oldest = cand;
                oldest->refs++;
            } else {
                need_retry = 1;
            }
        }
        pthread_mutex_unlock(&g_asyncup_mutex);
        if (oldest) {
            nvmtl_asyncup_complete_locked_or_free(oldest);
            continue;
        }
        if (need_retry) { sched_yield(); continue; }
        return -1;
    }
}

// Atomically read and clear an image's pending async-upload handle (the consume/finish-first decision).
static uint64_t nvmtl_asyncup_take(nvk_image *img)
{
    if (!img) return 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    const uint64_t token = nvmtl_up_before_consume(&s);
    img->up_token = 0;
    if (token) {
        nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
        au->img = NULL;
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
    return token;
}
static void nvmtl_asyncup_store(nvk_image *img, uint64_t token)
{
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    nvmtl_up_set(&s, token);
    img->up_token = s.infl;
    if (token) {
        nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
        au->img = img;
        au->refs++;
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
}
// Finish (fence-wait) and free a handle taken from an image. Called OUTSIDE the lock so one image's wait
// never blocks uploads to another; a no-op on 0 (which is every call on the synchronous path).
static void nvmtl_asyncup_finish(uint64_t token)
{
    if (!token) return;
    nvmtl_asyncup_complete_locked_or_free((nvmtl_asyncup *)(uintptr_t)token);
}
// Public guard for the consumers (readback, surface-out, migration, destroy): finish a pending upload first.
void nvmtl_vk_image_upload_barrier(nvk_image *img) { nvmtl_asyncup_finish(nvmtl_asyncup_take(img)); }

int nvmtl_vk_image_write_region_level(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_write_region_level_layer(q, img, src, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_write_region_level_layer(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    if (nvmtl_vk_reject_multisample_copy(img, "image_write_region")) return -1;
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_write_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x > lw || w > lw - x || y > lh || h > lh - y) { nvlog("image_write_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_write_region: origin (%u,%u) is not block-aligned (%ux%u blocks)", x, y, img->bw, img->bh); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t bytes = (size_t)cols * rows * bpp;
    // Decide sync vs async. Async gives the upload its own staging buffer + command buffer so the submission
    // can be left in flight; sync keeps the shared per-thread staging buffer and waits (the default path).
    nvmtl_up_state upst = { img->up_token };
    uint64_t finish_first = 0;
    const nvmtl_up_submit mode = nvmtl_up_before_upload(&upst, nvmtl_async_tex_upload(), &finish_first);
    nvmtl_asyncup *au = NULL;
    nvk_buffer *stageb, stage_sync;
    nvk_cmdbuf local_cb, *c;
    // a prior async upload to THIS image must land before we overwrite the texture or fall back to sync
    if (finish_first) nvmtl_asyncup_finish(nvmtl_asyncup_take(img));
    if (mode == NVMTL_UP_SUBMIT_ASYNC) {
        au = (nvmtl_asyncup *)calloc(1, sizeof *au);
        if (au) {
            au->refs = 1;
            if (nvmtl_upring_alloc_slot(bytes, au) != 0) {
                if (nvmtl_vk_buffer_create(bytes, 1, &au->stage)) { free(au); au = NULL; }   // fall back to sync
            }
        }
    }
    size_t stage_off = 0;
    if (au) {
        stageb = au->from_ring ? &g_upring_buf : &au->stage;
        stage_off = au->from_ring ? au->ring_off : 0;
        c = &au->cb;
    }
    else {
        if (nvmtl_vk_stage(q, bytes, &stage_sync)) return -1;
        stageb = &stage_sync; c = &local_cb;
    }
    uint8_t *dst = (uint8_t *)stageb->map + stage_off;
    for (uint32_t r = 0; r < rows; r++) memcpy(dst + (size_t)r * cols * bpp, (const uint8_t *)src + (size_t)r * row_bytes, (size_t)cols * bpp);
    if (nvmtl_vk_cmd_begin(q, c)) {
        if (au) {
            if (au->from_ring) {
                pthread_mutex_lock(&g_asyncup_mutex);
                nvmtl_upring_mark_done(&g_upring, au->ring_slot, au->ring_seq);
                au->refs--;
                pthread_mutex_unlock(&g_asyncup_mutex);
            } else nvmtl_vk_buffer_destroy(&au->stage);
            nvmtl_asyncup_release(au);
        }
        return -1;
    }
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { stage_off, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)stageb->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    if (au) {
        // submit without waiting; queue order + the SHADER_READ barrier above order the copy before any later
        // draw that samples this image, and the handle is finished before a readback, destroy or re-upload.
        if (nvmtl_vk_submit_begin_at(c, &au->infl, 0, 0, 0, "tex upload async")) {
            if (au->from_ring) {
                pthread_mutex_lock(&g_asyncup_mutex);
                nvmtl_upring_mark_done(&g_upring, au->ring_slot, au->ring_seq);
                au->refs--;
                pthread_mutex_unlock(&g_asyncup_mutex);
            } else nvmtl_vk_buffer_destroy(&au->stage);
            nvmtl_asyncup_release(au);
            return -1;
        }
        nvmtl_asyncup_store(img, (uint64_t)(uintptr_t)au);
        nvmtl_asyncup_release(au);
        return 0;
    }
    return nvmtl_vk_submit_wait(c);
}

int nvmtl_vk_image_read_region_level(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_read_region_level_layer(q, img, dst, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_read_region_level_layer(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    if (nvmtl_vk_reject_multisample_copy(img, "image_read_region")) return -1;
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_read_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x > lw || w > lw - x || y > lh || h > lh - y) { nvlog("image_read_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_read_region: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_read_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    img_to(&c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)stage.buf, 1, &bic);
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t r = 0; r < rows; r++) memcpy((uint8_t *)dst + (size_t)r * row_bytes, src + (size_t)r * cols * bpp, (size_t)cols * bpp);
    return 0;
}

int nvmtl_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image(&c, src, sx, sy, dst, dx, dy, w, h)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_buffer_to_image(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    return nvmtl_vk_copy_buffer_to_image_layer(q, b, off, row_bytes, img, x, y, w, h, 0);
}
int nvmtl_vk_copy_buffer_to_image_layer(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer_to_image_layer(&c, b, off, row_bytes, img, x, y, w, h, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_image_to_buffer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes)
{
    return nvmtl_vk_copy_image_to_buffer_layer(q, img, x, y, w, h, b, off, row_bytes, 0);
}
int nvmtl_vk_copy_image_to_buffer_layer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image_to_buffer_layer(&c, img, x, y, w, h, b, off, row_bytes, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

void nvmtl_vk_cmd_draw_indirect(nvk_cmdbuf *c, nvk_buffer *b, size_t off)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (c->nobind) return;
    NVMTL_SEMU_DRAW(c, pvkCmdDrawIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0));
}
int nvmtl_vk_cmd_draw_patches(nvk_cmdbuf *c, const nvk_pipeline *p, uint64_t fac, uint32_t istride, float scale, uint64_t cpx, uint64_t pix,
                              uint32_t start, uint32_t count, uint32_t instances, uint32_t baseInstance, nvk_buffer *ind, size_t indoff)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (c->nobind) return 0;
    if (!p || !p->tess || !fac) return -1;
    if (!ind && !nvmtl_tess_direct_draw_ok(count, instances)) return 0;
    struct { uint64_t fac, cpx, pix; uint32_t istride; float scale; uint64_t vb[NVMTL_TESS_NVB]; } pc;
    _Static_assert(sizeof pc == NVMTL_TESS_PC_BYTES, "the TESC's push-constant block is 96 bytes, offsets 0/8/16/24/28/32");
    memset(&pc, 0, sizeof pc); pc.fac = fac; pc.cpx = cpx; pc.pix = pix; pc.istride = istride; pc.scale = scale;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t k = 0; k < p->tess_nvb && k < NVMTL_TESS_NVB; k++) {
        uint32_t i = p->tess_vb[k]; nvmtl_slot *sl = t && i < NVMTL_NVIN ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h || !sl->address) { static int said; if (said++ < 8) nvlog("tess draw: the pipeline pulls "
            "control points from vertex buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        pc.vb[k] = sl->address + sl->off;
        if (pc.vb[k] & 3) { static int said2; if (said2++ < 8) nvlog("tess draw: vertex buffer index %u is bound at an offset that is not "
            "4-byte aligned — NOT drawn (the TESC loads whole words)", i); return -1; }
    }
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, sizeof pc, &pc);
    pvkCmdSetPrimitiveTopology(c->cb, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    pvkCmdSetPrimitiveRestartEnable(c->cb, VK_FALSE);
    if (ind) pvkCmdDrawIndirect(c->cb, (VkBuffer)ind->buf, indoff, 1, 0);
    else pvkCmdDraw(c->cb, count, instances, start, baseInstance);
    { static int told; if (!told++) nvlog("tess: first patch draw in this process (%s)", ind ? "indirect" : "direct"); }
    return 0;
}
void nvmtl_vk_cmd_draw_indexed_indirect(nvk_cmdbuf *c, nvk_buffer *idx, size_t idxOff, int is32, nvk_buffer *b, size_t off)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (!nvmtl_index_range_ok(idx, idxOff)) return;
    pvkCmdBindIndexBuffer(c->cb, (VkBuffer)idx->buf, idxOff, is32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    if (c->nobind) return;
    NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexedIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0));
}
void nvmtl_vk_cmd_dispatch_indirect(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_cb_diag_pipe(c, p, 2u, 1u);
    c->diag_draw_count++;
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)p->pipe);
    if (c->nobind) return;
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
}

void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}
void nvmtl_vk_cmd_barrier_c2c(nvk_cmdbuf *c)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}

int nvmtl_vk_rt_available(void) { return nvmtl_vk_init() ? 0 : g_rt; }
static int nvmtl_vk_rt_descriptor_ready(void) { return nvmtl_vk_init() ? 0 : g_rt_desc; }
static int nvmtl_vk_supports_raytracing(void)
{
    return nvmtl_rt_supports_raytracing(nvmtl_vk_rt_available(), nvmtl_vk_rt_descriptor_ready());
}

static uint32_t nvmtl_fill_geometries(const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, int instance,
                                      VkAccelerationStructureGeometryKHR *out, uint32_t *counts)
{
    if (instance) {
        out[0] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL, VK_GEOMETRY_TYPE_INSTANCES_KHR };
        out[0].geometry.instances = (VkAccelerationStructureGeometryInstancesDataKHR){
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, NULL, VK_FALSE, { .deviceAddress = instances_addr } };
        counts[0] = instance_count;
        return 1;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL,
                                                        g[i].is_boxes ? VK_GEOMETRY_TYPE_AABBS_KHR : VK_GEOMETRY_TYPE_TRIANGLES_KHR };
        if (g[i].is_boxes)
            out[i].geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, NULL, { .deviceAddress = g[i].boxes }, g[i].box_stride };
        else
            out[i].geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, NULL, (VkFormat)g[i].vertex_format,
                { .deviceAddress = g[i].vertices }, g[i].stride, g[i].max_vertex, (VkIndexType)g[i].index_type,
                { .deviceAddress = g[i].indices }, { .deviceAddress = 0 } };
        out[i].flags = g[i].opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
        counts[i] = g[i].count;
    }
    return n;
}

int nvmtl_vk_accel_sizes(const nvmtl_geom *g, uint32_t n, int instance, uint32_t instance_count, size_t *as_size, size_t *scratch_size)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    if (n > NVMTL_MAX_GEOMS) { nvlog("vk: %u geometries in one acceleration structure — more than %d carried", n, NVMTL_MAX_GEOMS); return -1; }
    static VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static uint32_t counts[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, 0, instance_count, instance, geoms, counts);
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, VK_NULL_HANDLE, ng, geoms, NULL, { .deviceAddress = 0 } };
    VkAccelerationStructureBuildSizesInfoKHR sz = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    pvkGetAccelerationStructureBuildSizesKHR(g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, counts, &sz);
    *as_size = sz.accelerationStructureSize; *scratch_size = sz.buildScratchSize;
    return 0;
}

int nvmtl_vk_accel_create(nvk_buffer *backing, size_t size, int instance, nvk_accel *out)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    memset(out, 0, sizeof *out);
    VkAccelerationStructureCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, NULL, 0, (VkBuffer)backing->buf, 0, size,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, 0 };
    VkAccelerationStructureKHR as;
    VKCK(pvkCreateAccelerationStructureKHR(g_dev, &ci, NULL, &as), "vkCreateAccelerationStructureKHR");
    VkAccelerationStructureDeviceAddressInfoKHR ai = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, NULL, as };
    out->as = as; out->addr = pvkGetAccelerationStructureDeviceAddressKHR(g_dev, &ai); out->size = size; out->instance = instance;
    return 0;
}

void nvmtl_vk_accel_destroy(nvk_accel *a)
{
    if (a->as && pvkDestroyAccelerationStructureKHR) pvkDestroyAccelerationStructureKHR(g_dev, (VkAccelerationStructureKHR)a->as, NULL);
    a->as = NULL;
}

int nvmtl_vk_cmd_build_accel(nvk_cmdbuf *c, nvk_accel *dst, const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, uint64_t scratch_addr)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!g_rt || !dst->as) return -1;
    if (n > NVMTL_MAX_GEOMS) return -1;
    static VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static uint32_t counts[NVMTL_MAX_GEOMS];
    static VkAccelerationStructureBuildRangeInfoKHR ranges[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, instances_addr, instance_count, dst->instance, geoms, counts);
    for (uint32_t i = 0; i < ng; i++) ranges[i] = (VkAccelerationStructureBuildRangeInfoKHR){ counts[i], 0, 0, 0 };
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        dst->instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, (VkAccelerationStructureKHR)dst->as, ng, geoms, NULL, { .deviceAddress = scratch_addr } };
    const VkAccelerationStructureBuildRangeInfoKHR *rp = ranges;
    pvkCmdBuildAccelerationStructuresKHR((VkCommandBuffer)c->cb, 1, &bi, &rp);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_accel(nvk_cmdbuf *c, nvk_accel *src, nvk_accel *dst)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!g_rt || !src->as || !dst->as || !pvkCmdCopyAccelerationStructureKHR) return -1;
    VkCopyAccelerationStructureInfoKHR ci = { VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, NULL,
        (VkAccelerationStructureKHR)src->as, (VkAccelerationStructureKHR)dst->as, VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR };
    pvkCmdCopyAccelerationStructureKHR((VkCommandBuffer)c->cb, &ci);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_convert_instances(const void *mtl, uint32_t stride, uint32_t count, const uint64_t *as_addrs, uint32_t n_as, void *out,
                               uint32_t mtl_type, uint32_t *uid_out, const uint32_t *as_ift)
{
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *src = (const uint8_t *)mtl + (size_t)i * stride;
        const float *m = (const float *)src; const uint32_t *w = (const uint32_t *)(src + 48);
        VkAccelerationStructureInstanceKHR *d = (VkAccelerationStructureInstanceKHR *)out + i;
        memset(d, 0, sizeof *d);
        for (int r = 0; r < 3; r++) for (int col = 0; col < 4; col++) d->transform.matrix[r][col] = m[col * 3 + r];
        uint32_t options = w[0], mask = w[1], ift = w[2], as_index = w[3];
        uint32_t user = mtl_type == 1 ? w[4] : mtl_type == 3 ? w[3] : 0;
        if (uid_out) uid_out[i] = user;
        d->instanceCustomIndex = user & 0xFFFFFF;
        d->mask = mask & 0xFF;
        const uint32_t add = (mtl_type != 3 && as_ift && as_index < n_as) ? as_ift[as_index] : 0;
        uint64_t slot = (uint64_t)ift + (add & 0x7FFFFFu);
        if (slot > 0x7FFFFFu) { static unsigned said; if (said++ < 4)
            nvlog("vk: instance %u intersection function table slot %llu is past 0x7FFFFF - the table reads slot %u", i, (unsigned long long)slot, ift & 0x7FFFFFu);
            slot = ift & 0x7FFFFFu; }
        d->instanceShaderBindingTableRecordOffset = (uint32_t)slot | (add & 0x800000u);
        d->flags = options & 0xF;
        if (mtl_type == 3) {
            uint64_t ref; memcpy(&ref, src + 64, 8);
            d->accelerationStructureReference = ref;
            if (!ref) nvlog("vk: indirect instance %u names a nil structure - it is inactive", i);
        } else if (as_index < n_as) d->accelerationStructureReference = as_addrs[as_index];
        else { d->accelerationStructureReference = 0; nvlog("vk: instance %u names structure %u of %u — dropped", i, as_index, n_as); }
    }
    return 0;
}

int nvmtl_vk_image_write_region(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_write_region_level(q, img, src, row_bytes, x, y, w, h, 0); }
int nvmtl_vk_image_read_region(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_read_region_level(q, img, dst, row_bytes, x, y, w, h, 0); }

int nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *img)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_image_gen_mipmaps(&c, img)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_image_view_create(nvk_image *img, int bgra, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    return nvmtl_vk_image_view_create_ex(img, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 0, baseLevel, levelCount, out_view);
}
static VkImageViewType nvmtl_vk_view_type_of(const nvk_image *img) {
    switch (img->mtl_type) { case 0: return VK_IMAGE_VIEW_TYPE_1D; case 1: return VK_IMAGE_VIEW_TYPE_1D_ARRAY; case 3: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case 5: return VK_IMAGE_VIEW_TYPE_CUBE; case 6: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; case 7: return VK_IMAGE_VIEW_TYPE_3D; default: return VK_IMAGE_VIEW_TYPE_2D; }
}
static uint32_t nvmtl_vk_view_layers_of(const nvk_image *img) { return img->mtl_type == 7 ? 1u : (img->layers ? img->layers : 1u); }
int nvmtl_vk_image_view_create_ex(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) {
        nvlog("image_view_create: levels [%u,%u) is outside the %u level(s) this texture has", baseLevel, baseLevel + levelCount, img->mips);
        return -1;
    }
    VkFormat fmt = (VkFormat)vkfmt;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(view)");
    *out_view = v;
    return 0;
}
int nvmtl_vk_image_view_create_aspect(nvk_image *img, uint32_t vkfmt, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) { nvlog("image_view_create(aspect): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, img->mips); return -1; }
    if (img->fmt != vkfmt) { nvlog("image_view_create(aspect): view format %u is not the image's format %u", vkfmt, img->fmt); return -1; }
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(aspect view)");
    *out_view = v;
    return 0;
}
void nvmtl_vk_image_view_destroy(void *view) { if (view) pvkDestroyImageView(g_dev, (VkImageView)view, NULL); }
int nvmtl_vk_texel_on(void) { return g_mutable && pvkCreateBufferView != NULL; }
int nvmtl_vk_texel_view_create(nvk_buffer *b, size_t offset, size_t range, uint32_t vkfmt, int storage, void **alias, void **view, int *storage_ok)
{
    *alias = *view = NULL; if (storage_ok) *storage_ok = 0;
    if (!nvmtl_vk_texel_on()) { nvlog("texel buffer: not carried on this device (mutable descriptors %d, vkCreateBufferView %s)", g_mutable, pvkCreateBufferView ? "yes" : "NO"); return -1; }
    if (!b || !b->buf || !b->mem) { nvlog("texel buffer: the buffer has no memory of its own (pooled/imported) — not carried"); return -1; }
    if (!range || offset + range > b->size) { nvlog("texel buffer: [%zu,+%zu) is outside the %zu-byte buffer", offset, range, b->size); return -1; }
    static PFN_vkGetPhysicalDeviceFormatProperties gfp; if (!gfp) gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties fp = { 0 }; if (gfp) gfp(g_pdev, (VkFormat)vkfmt, &fp);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) { nvlog("texel buffer: VkFormat %u is not a uniform texel format on this device", vkfmt); return -1; }
    const int st = storage && (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
    if (storage && !st) { static int said; if (said++ < 4) nvlog("texel buffer: VkFormat %u is not a STORAGE texel format — the texture reads, its writes are refused", vkfmt); }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, range,
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | (st ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0), VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer ab = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &ab), "vkCreateBuffer(texel alias)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, ab, &mr);
    const VkDeviceSize at = (VkDeviceSize)b->moff + offset;
    if (mr.alignment && at % mr.alignment) {
        nvlog("texel buffer: offset %llu is not a multiple of the texel alignment %llu — refused", (unsigned long long)at, (unsigned long long)mr.alignment);
        pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkResult r = pvkBindBufferMemory(g_dev, ab, (VkDeviceMemory)b->mem, at);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkBindBufferMemory(alias) -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkBufferViewCreateInfo vci = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, ab, (VkFormat)vkfmt, 0, range };
    VkBufferView v = VK_NULL_HANDLE;
    r = pvkCreateBufferView(g_dev, &vci, NULL, &v);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkCreateBufferView -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    *alias = ab; *view = v; if (storage_ok) *storage_ok = st;
    return 0;
}
void nvmtl_vk_texel_view_destroy(void *alias, void *view)
{
    if (view && pvkDestroyBufferView) pvkDestroyBufferView(g_dev, (VkBufferView)view, NULL);
    if (alias) pvkDestroyBuffer(g_dev, (VkBuffer)alias, NULL);
}
int nvmtl_vk_bind_texel_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int storage)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NTEX) { nvlog("bind texel view: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    int rc = nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEXBUF, view, 0);
    if (index < NVMTL_NSTEX) nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, storage && view ? NVMTL_SLOT_TEXBUF : NVMTL_SLOT_NONE, storage ? view : NULL, 0);
    return rc;
}
static void nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4])
{
    /* Also traces OpTypePointer -> OpTypeArray/OpTypeRuntimeArray ->
     * OpTypeImage(Dim=Buffer), so a texel-buffer array marks every slot. */
    nvmtl_spirv_texel_mask_impl(p, n, out);
}

int nvmtl_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NTEX) { nvlog("bind texture view: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    const nvmtl_slot *was = (c->table && set < 2) ? &((nvmtl_bindtable *)c->table)->s[set][NVMTL_NBUF + index] : NULL;
    const int same = was && was->kind == NVMTL_SLOT_TEX && was->h == view;
    int r = nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEX, view, 0);
    if (!r && !same && c->table && set < 2) { extern uint32_t nvmtl_bl_slot(void *); ((nvmtl_bindtable *)c->table)->s[set][NVMTL_NBUF + index].size = view ? nvmtl_bl_slot(view) : 0; }
    return r;
}
int nvmtl_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (index >= NVMTL_NSTEX) return -1;
    return nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, view ? NVMTL_SLOT_TEX : NVMTL_SLOT_NONE, view, 0);
}

int nvmtl_vk_have_polygon_mode(void) { return g_dyn3; }
int nvmtl_vk_have_provoking_last(void) { return g_provoking; }
void nvmtl_vk_cmd_set_provoking_last(nvk_cmdbuf *c, int last)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    if (g_provoking)
        pvkCmdSetProvokingVertexModeEXT(c->cb, last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
}
int nvmtl_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!g_dyn3 || !pvkCmdSetPolygonModeEXT) return -1;
    pvkCmdSetPolygonModeEXT(c->cb, line ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    return 0;
}

#include "nvmtl_visibility_sum_spv.h"
static pthread_mutex_t g_visibility_sum_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_visibility_sum_pipeline;
static VkPipelineLayout g_visibility_sum_layout;

static int nvmtl_visibility_sum_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_visibility_sum_lock);
    if (g_visibility_sum_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                   sizeof nvmtl_visibility_sum_spv, nvmtl_visibility_sum_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 24 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                          stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (pvkCreateComputePipelines(g_dev, g_vk_pipe_cache, 1, &pi, NULL, &pipeline) == VK_SUCCESS) {
            nvmtl_pipe_cache_note_pipeline();
            g_visibility_sum_layout = layout; g_visibility_sum_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_visibility_sum_lock);
    return rc;
}

int nvmtl_vk_cmd_sum_occlusion(nvk_cmdbuf *c, nvk_buffer *src, size_t first, uint32_t count, nvk_buffer *dst, size_t offset)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!c || c->in_rp || !src || !dst || !count || first > src->size / 8 ||
        count > src->size / 8 - first || (offset & 7) || offset > dst->size || dst->size - offset < 8 ||
        nvmtl_visibility_sum_init()) return -1;
    struct { uint64_t src, dst; uint32_t count, pad; } args = {
        nvmtl_vk_buffer_address(src) + first * 8,
        nvmtl_vk_buffer_address(dst) + offset, count, 0
    };
    if (!args.src || !args.dst) return -1;
    nvmtl_vk_cmd_barrier(c);
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_visibility_sum_pipeline);
    pvkCmdPushConstants(c->cb, g_visibility_sum_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof args, &args);
    pvkCmdDispatch(c->cb, 1, 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

enum { NVMTL_OCCLUSION_PAGE = 128 };
typedef struct nvmtl_occlusion_page {
    struct nvmtl_occlusion_page *next;
    VkQueryPool pool;
    uint32_t base;
} nvmtl_occlusion_page;

static nvmtl_occlusion_page *nvmtl_occlusion_find(nvk_cmdbuf *c, uint32_t query)
{
    for (nvmtl_occlusion_page *p = c->occlusion_pages; p; p = p->next)
        if (query >= p->base && query - p->base < NVMTL_OCCLUSION_PAGE) return p;
    return NULL;
}

int nvmtl_vk_cmd_alloc_occlusion(nvk_cmdbuf *c, uint32_t *query)
{
    if (!c || !c->cb || !query || !g_host_query_reset || !g_occlusion_precise ||
        !pvkResetQueryPool || c->occlusion_count == UINT32_MAX) {
        nvlog("visibility: precise host-reset queries unavailable"); return -1;
    }
    const uint32_t idx = c->occlusion_count;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p) {
        p = calloc(1, sizeof *p);
        if (!p) return -1;
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                                    VK_QUERY_TYPE_OCCLUSION, NVMTL_OCCLUSION_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return -1; }
        pvkResetQueryPool(g_dev, p->pool, 0, NVMTL_OCCLUSION_PAGE);
        p->base = idx; p->next = c->occlusion_pages; c->occlusion_pages = p;
    }
    *query = idx; c->occlusion_count++;
    return 0;
}

void nvmtl_vk_cmd_retire_occlusion(nvk_cmdbuf *c)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_occlusion_page *p = c->occlusion_pages;
    while (p) {
        nvmtl_occlusion_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    c->occlusion_pages = NULL; c->occlusion_count = 0;
}

int nvmtl_vk_cmd_begin_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p || !c->in_rp) return -1;
    pvkCmdBeginQuery(c->cb, p->pool, idx - p->base, VK_QUERY_CONTROL_PRECISE_BIT);
    return 0;
}

void nvmtl_vk_cmd_end_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (p && c->in_rp) pvkCmdEndQuery(c->cb, p->pool, idx - p->base);
}

int nvmtl_vk_cmd_copy_occlusion(nvk_cmdbuf *c, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, first);
    if (!p || !count || c->in_rp || first - p->base + count > NVMTL_OCCLUSION_PAGE ||
        !dst || !dst->buf || off > dst->size || (size_t)count * 8 > dst->size - off) return -1;
    pvkCmdCopyQueryPoolResults(c->cb, p->pool, first - p->base, count, (VkBuffer)dst->buf, off, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    return 0;
}

int nvmtl_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!g_clip || !pvkCmdSetDepthClipEnableEXT) return -1;
    pvkCmdSetDepthClipEnableEXT(c->cb, clip ? VK_TRUE : VK_FALSE);
    return 0;
}

#define NVMTL_COUNTER_PAGE 64u
typedef struct nvmtl_counter_state { uint32_t count; nvk_buffer values; } nvmtl_counter_state;
typedef struct nvmtl_counter_page { struct nvmtl_counter_page *next; VkQueryPool pool; uint32_t used; } nvmtl_counter_page;
typedef struct { nvmtl_counter_state *state; VkQueryPool pool; uint32_t query, index; } nvmtl_counter_write;
typedef struct {
    nvk_cmdbuf reset;
    nvmtl_counter_page *pages;
    nvmtl_counter_write *pending;
    size_t count, capacity;
    unsigned reset_ended;
} nvmtl_counter_recording;

static int nvmtl_counter_fail(nvk_cmdbuf *c) { if (c) c->encoding_error = 1; return -1; }
static void nvmtl_counter_memory_barrier(nvk_cmdbuf *c)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c)
{
    if (!c || c->encoding_error) return -1;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r || !r->count) return 0;
    if (c->in_rp) return nvmtl_counter_fail(c);
    for (size_t i = 0; i < r->count; ++i) {
        nvmtl_counter_write *w = &r->pending[i];
        nvmtl_counter_memory_barrier(c);
        pvkCmdCopyQueryPoolResults(c->cb, w->pool, w->query, 1,
            (VkBuffer)w->state->values.buf, (VkDeviceSize)w->index * 8, 8,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    r->count = 0;
    nvmtl_counter_memory_barrier(c);
    return 0;
}
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset)
{
    *reset = VK_NULL_HANDLE;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return 0;
    if (r->reset_ended || !r->reset.cb || r->reset.in_rp) return nvmtl_counter_fail(c);
    if (pvkEndCommandBuffer(r->reset.cb) != VK_SUCCESS) return nvmtl_counter_fail(c);
    r->reset_ended = 1; *reset = (VkCommandBuffer)r->reset.cb;
    return 0;
}
static void nvmtl_counter_retire(nvk_cmdbuf *c)
{
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return;
    r->reset.wseq = c->wseq;
    nvmtl_cmd_retire(&r->reset);
    for (nvmtl_counter_page *p = r->pages; p;) {
        nvmtl_counter_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    free(r->pending); free(r); c->counter_recording = NULL;
}
void *nvmtl_vk_ts_pool_create(uint32_t count)
{
    if (!count || (size_t)count > SIZE_MAX / 8 || nvmtl_vk_init() || !g_timestamp_bits || !pvkCreateQueryPool || !pvkCmdWriteTimestamp || !pvkCmdResetQueryPool || !pvkCmdCopyQueryPoolResults) return NULL;
    nvmtl_counter_state *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->count = count;
    if (nvmtl_vk_buffer_create((size_t)count * 8, 1, &s->values) || !s->values.map) {
        nvmtl_vk_buffer_destroy(&s->values); free(s); return NULL;
    }
    memset(s->values.map, 0, (size_t)count * 8);
    return s;
}
void nvmtl_vk_ts_pool_destroy(void *pool)
{
    nvmtl_counter_state *s = pool;
    if (!s) return;
    if (g_dev && g_state == 1) nvmtl_vk_buffer_destroy(&s->values);
    free(s);
}
int nvmtl_vk_cmd_ts_write(nvk_cmdbuf *c, void *pool, uint32_t idx, int barrier)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || idx >= s->count || c->encoding_error) return nvmtl_counter_fail(c);
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) {
        r = calloc(1, sizeof *r);
        if (!r) return nvmtl_counter_fail(c);
        c->counter_recording = r;
        if (nvmtl_vk_cmd_begin(NULL, &r->reset)) return nvmtl_counter_fail(c);
    }
    if (r->reset_ended) return nvmtl_counter_fail(c);
    if (r->count == r->capacity) {
        size_t cap = r->capacity ? r->capacity * 2 : 16;
        if (cap < r->capacity || cap > SIZE_MAX / sizeof *r->pending) return nvmtl_counter_fail(c);
        void *q = realloc(r->pending, cap * sizeof *r->pending);
        if (!q) return nvmtl_counter_fail(c);
        r->pending = q; r->capacity = cap;
    }
    nvmtl_counter_page *p = r->pages;
    if (!p || p->used == NVMTL_COUNTER_PAGE) {
        p = calloc(1, sizeof *p);
        if (!p) return nvmtl_counter_fail(c);
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
            VK_QUERY_TYPE_TIMESTAMP, NVMTL_COUNTER_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return nvmtl_counter_fail(c); }
        p->next = r->pages; r->pages = p;
        pvkCmdResetQueryPool(r->reset.cb, p->pool, 0, NVMTL_COUNTER_PAGE);
    }
    uint32_t query = p->used++;
    pvkCmdWriteTimestamp(c->cb, barrier ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        p->pool, query);
    r->pending[r->count++] = (nvmtl_counter_write){s, p->pool, query, idx};
    return c->in_rp ? 0 : nvmtl_counter_flush(c);
}
int nvmtl_vk_cmd_ts_resolve(nvk_cmdbuf *c, void *pool, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || !count || first > s->count || count > s->count-first ||
        !dst || !dst->buf || (off & 7) || off > dst->size || (size_t)count*8 > dst->size-off || c->in_rp)
        return nvmtl_counter_fail(c);
    if (nvmtl_counter_flush(c)) return -1;
    nvmtl_counter_memory_barrier(c);
    if (nvmtl_vk_cmd_copy_buffer(c, &s->values, (size_t)first*8, dst, off, (size_t)count*8)) return nvmtl_counter_fail(c);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
int nvmtl_vk_ts_read(void *pool, uint32_t first, uint32_t count, uint64_t *out)
{
    nvmtl_counter_state *s = pool;
    if (!s || !out || !count || first > s->count || count > s->count-first || !s->values.map || g_state != 1) return -1;
    memcpy(out, (const char *)s->values.map + (size_t)first*8, (size_t)count*8);
    return 0;
}
static pthread_mutex_t g_cal_lock = PTHREAD_MUTEX_INITIALIZER;
static VkQueryPool g_cal_pool;
static int64_t g_cal_off;
static uint64_t g_cal_at;
int nvmtl_vk_gpu_timestamp(uint64_t *cpu_ns, uint64_t *gpu)
{
    pthread_mutex_lock(&g_cal_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!g_cal_at || now - g_cal_at > 1000000000ull) {
        if (!g_cal_pool && !nvmtl_vk_init() && g_timestamp_bits && pvkCreateQueryPool) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                VK_QUERY_TYPE_TIMESTAMP, 1, 0 };
            VkQueryPool pool = VK_NULL_HANDLE;
            if (pvkCreateQueryPool(g_dev, &qi, NULL, &pool) == VK_SUCCESS) g_cal_pool = pool;
        }
        uint64_t best = UINT64_MAX; int64_t off = 0;
        for (int k = 0; g_cal_pool && k < 3; k++) {
            nvk_cmdbuf cb; if (nvmtl_vk_cmd_begin(NULL, &cb)) break;
            pvkCmdResetQueryPool(cb.cb, g_cal_pool, 0, 1);
            pvkCmdWriteTimestamp(cb.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_cal_pool, 0);
            const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const int rc = nvmtl_vk_submit_wait(&cb);
            const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (rc) break;
            uint64_t result[2] = {0};
            VkResult qr = pvkGetQueryPoolResults(g_dev, g_cal_pool, 0, 1,
                sizeof result, result, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            const uint64_t g = result[0];
            if (qr != VK_SUCCESS || !result[1] || !g) break;
            if (t1 - t0 < best) { best = t1 - t0; off = (int64_t)(g - (t0 + (t1 - t0) / 2)); }
        }
        if (best != UINT64_MAX) {
            if (!g_cal_at || llabs(off - g_cal_off) > 1000000)
                nvlog("counters: GPU clock %s - gpu - cpu = %lld ns, bracket %llu ns (tightest of 3)",
                      g_cal_at ? "RE-CALIBRATED, offset moved" : "calibrated", (long long)off, (unsigned long long)best);
            g_cal_off = off; g_cal_at = now;
        }
    }
    const int ok = g_cal_at != 0;
    now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpu_ns) *cpu_ns = now;
    if (gpu) *gpu = ok ? (uint64_t)((int64_t)now + g_cal_off) : 0;
    pthread_mutex_unlock(&g_cal_lock);
    return ok ? 0 : -1;
}

uint64_t nvmtl_vk_buffer_address(nvk_buffer *b)
{
    if (!b || !b->buf || !pvkGetBufferDeviceAddress) return 0;
    VkBufferDeviceAddressInfo i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, (VkBuffer)b->buf };
    return pvkGetBufferDeviceAddress(g_dev, &i);
}

int nvmtl_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    nvmtl_vk_cmd_barrier(c);
    uint32_t word = value; word |= word << 8; word |= word << 16;
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, size, word);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if ((offset & 3) || offset > b->size || b->size - offset < 4) return -1;
    nvmtl_vk_cmd_barrier(c);
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, 4, word);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!size) return 0;
    if (srcOff > src->size || size > src->size-srcOff || dstOff > dst->size || size > dst->size-dstOff) return -1;
    nvmtl_vk_cmd_barrier(c);
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(c->cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_image(nvk_cmdbuf *c, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    return nvmtl_vk_cmd_copy_image_sub(c, src, 0, 0, sx, sy, dst, 0, 0, dx, dy, w, h);
}

static inline uint32_t nvmtl_lvl(uint32_t d, uint32_t l) { d >>= l; return d ? d : 1; }
int nvmtl_vk_cmd_copy_buffer_to_image_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    return nvmtl_vk_cmd_copy_buffer_to_image_level_layer(c, b, off, row_bytes, img, x, y, w, h, 0, layer);
}
int nvmtl_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    if (nvmtl_vk_reject_multisample_copy(img, "copy_buffer_to_image")) return -1;
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_buffer_to_image: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || (uint64_t)(rows-1)*row_bytes+tight > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_buffer_to_image: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)b->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_image_to_buffer_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    return nvmtl_vk_cmd_copy_image_to_buffer_level_layer(c, img, x, y, w, h, b, off, row_bytes, 0, layer);
}
int nvmtl_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t level, uint32_t layer)
{
    if (nvmtl_vk_reject_multisample_copy(img, "copy_image_to_buffer")) return -1;
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_image_to_buffer: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || (uint64_t)(rows-1)*row_bytes+tight > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_image_to_buffer: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)b->buf, 1, &bic);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_image_gen_mipmaps(nvk_cmdbuf *c, nvk_image *img)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!img->mips || img->mips < 2) { nvlog("generateMipmaps: texture has %u level(s); nothing to generate", img->mips); return 0; }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    int32_t mw = (int32_t)img->w, mh = (int32_t)img->h;
    for (uint32_t i = 1; i < img->mips; i++) {
        VkImageSubresourceRange src = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, 1 };
        VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, src };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
        VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 }, { { 0, 0, 0 }, { mw, mh, 1 } },
                          { VK_IMAGE_ASPECT_COLOR_BIT, i,     0, 1 }, { { 0, 0, 0 }, { nw, nh, 1 } } };
        pvkCmdBlitImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        mw = nw; mh = nh;
    }
    VkImageMemoryBarrier fin[2] = {
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, 0, img->mips - 1, 0, 1 } },
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, img->mips - 1, 1, 0, 1 } },
    };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, fin);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

#define NVMTL_BUFFER_USAGE (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | \
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | \
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE)
static uint32_t heap_memtype_bits(void)
{
    static uint32_t bits; static int done;
    if (done) return bits;
    bits = ~0u;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); bits &= mr.memoryTypeBits; pvkDestroyBuffer(g_dev, b, NULL); }
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, { 64, 64, 1 }, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    ici.format = VK_FORMAT_D32_SFLOAT_S8_UINT; ici.usage = NVMTL_DEPTH_USAGE; im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    done = 1;
    nvlog("vk: placement-heap memory types: 0x%x", bits);
    return bits;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out);
int nvmtl_vk_heap_create(size_t size, int host_visible, nvk_heap *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_heap pending = {0};
    const int r = nvmtl_vk_heap_create_body(size, host_visible, &pending);
    if (r) memset(out, 0, sizeof *out);
    else *out = pending;
    nvmtl_perf_note(NVP_HEAP, t0, size);
    return r;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->size = size; out->host_visible = host_visible;
    uint32_t bits = heap_memtype_bits();
    int mt = memtype(bits, host_visible ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type serves a %s placement heap (bits 0x%x)", host_visible ? "shared" : "private", bits); return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, size, (uint32_t)mt };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    { uint64_t hbud = 0, hused = 0, hfree = 0; int hmeas = 0;
      int hgate = host_visible ? 0 : nvmtl_vk_vram_wall(size, &hfree, &hbud, &hused, &hmeas);
      VkResult r_ = hgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY : pvkAllocateMemory(g_dev, &mai, NULL, &mem);
      if (r_ == VK_SUCCESS && !host_visible) nvmtl_vk_budget_charge(size);
      if (r_ == VK_ERROR_OUT_OF_DEVICE_MEMORY && !host_visible) {
          int mt2 = -1; for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) if ((bits & (1u << i)) && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt2 = (int)i; break; }
          if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r_ = pvkAllocateMemory(g_dev, &mai, NULL, &mem); mt = mt2;
              if (r_ == VK_SUCCESS) { g_heap_vram_refused++;
                  nvlog("vk: private placement heap of %zu bytes REFUSED VRAM (%s) -> SYSTEM MEMORY: %llu MB free, "
                        "%llu MB headroom, heapUsage %llu of budget %llu MB (%s), %llu heaps refused so far",
                        size, hgate ? "our soft gate" : "RM refused it", (unsigned long long)(hfree >> 20),
                        (unsigned long long)(NVMTL_VRAM_HEADROOM >> 20), (unsigned long long)(hused >> 20),
                        (unsigned long long)(hbud >> 20), hmeas ? "measured" : "estimated",
                        (unsigned long long)g_heap_vram_refused); } }
      }
      if (r_ != VK_SUCCESS) { nvlog("vk: vkAllocateMemory(placement heap) -> %d", r_); return -1; } }
    out->mem = mem; out->memtype = (uint32_t)mt;
    if (host_visible) {
        VkResult mapped = pvkMapMemory(g_dev, mem, 0, VK_WHOLE_SIZE, 0, &out->map);
        if (mapped != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    g_alloc_bytes += size;
    return 0;
}
void nvmtl_vk_heap_destroy(nvk_heap *h)
{
    if (g_state != 1 || !h || !h->mem) return;
    if (h->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)h->mem); h->map = NULL; }
    pvkFreeMemory(g_dev, (VkDeviceMemory)h->mem, NULL); g_alloc_bytes -= h->size;
    memset(h, 0, sizeof *h);
}
static int placed_ok(const VkMemoryRequirements *mr, const nvk_heap *heap, size_t offset, const char *what)
{
    if (!(mr->memoryTypeBits & (1u << heap->memtype))) { nvlog("vk: %s cannot live in memory type %u", what, heap->memtype); return -1; }
    if (mr->alignment && (offset % mr->alignment)) { nvlog("vk: %s offset %zu breaks alignment %llu", what, offset, (unsigned long long)mr->alignment); return -1; }
    if (offset + mr->size > heap->size) { nvlog("vk: %s at %zu + %llu overruns the heap (%zu)", what, offset, (unsigned long long)mr->size, heap->size); return -1; }
    return 0;
}
int nvmtl_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer(placed)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    if (placed_ok(&mr, heap, offset, "placed buffer")) { pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1; }
    if (pvkBindBufferMemory(g_dev, out->buf, (VkDeviceMemory)heap->mem, offset) != VK_SUCCESS) {
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1;
    }
    out->mem = heap->mem; out->placed = 1; out->alloc = 0; out->htype = (int)heap->memtype + 1;
    out->moff = offset;
    out->map = heap->map ? (char *)heap->map + offset : NULL;
    g_buf_made++;
    return 0;
}

static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out);
int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_buffer_alias_lifetime_body(w, h, vkfmt, bpp, a8, storage, render, b, offset, row_pitch, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    if (nvmtl_vk_init() || !b || !b->buf || !b->mem || !w || !h) { nvlog("buffer texture: no buffer memory to alias (%ux%u)", w, h); return -1; }
    { uint32_t bw = 0, bh = 0, bb = 0;
      if (nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb)) { nvlog("buffer texture: VkFormat %u is block-compressed; a linear alias of it is not built", vkfmt); return -1; } }
    if (!bpp) bpp = 4;
    if (row_pitch < (size_t)w * bpp || row_pitch > UINT32_MAX || row_pitch % bpp) {
        nvlog("buffer texture: bytesPerRow %zu cannot hold %u texels of %u B", row_pitch, w, bpp); return -1; }
    if (g_linmod && row_pitch % 32) {
        nvlog("buffer texture: bytesPerRow %zu is not a multiple of 32 B (the texture header's linear pitch unit)", row_pitch); return -1; }
    if (offset > b->size || (size_t)row_pitch * (h - 1) + (size_t)w * bpp > b->size - offset) {
        nvlog("buffer texture: %ux%u at offset %zu pitch %zu overruns the %zu-byte buffer", w, h, offset, row_pitch, b->size); return -1; }
    PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties fp; memset(&fp, 0, sizeof fp);
    if (gfp) gfp(g_pdev, (VkFormat)vkfmt, &fp);
    VkFormatFeatureFlags lf = fp.linearTilingFeatures;
    if (!(lf & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { nvlog("buffer texture: VkFormat %u cannot be sampled LINEAR (features 0x%x)", vkfmt, (unsigned)lf); return -1; }
    int wantS = storage, wantR = render;
    storage = storage && !a8 && (lf & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    render = render && (lf & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    if (wantS != storage || wantR != render)
        nvlog("buffer texture: VkFormat %u linear features 0x%x drop%s%s", vkfmt, (unsigned)lf, wantS != storage ? " ShaderWrite" : "", wantR != render ? " RenderTarget" : "");
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp;
    out->storage = storage ? 1 : 0; out->mtl_type = 2; out->layers = 1;
    VkSubresourceLayout pl = { 0, 0, (VkDeviceSize)row_pitch, 0, 0 };
    VkImageDrmFormatModifierExplicitCreateInfoEXT eci = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL,
        0 , 1, &pl };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, g_linmod ? (void *)&eci : NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt,
        { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, g_linmod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) | (render ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_PREINITIALIZED };
    uint32_t vp = a8 ? 0 : nvmtl_vk_srgb_pair(vkfmt);
    VkFormat vfl[2] = { (VkFormat)vkfmt, (VkFormat)vp };
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, ici.pNext, 2, vfl };
    if (vp) {
        VkFormatProperties pp; memset(&pp, 0, sizeof pp); if (gfp) gfp(g_pdev, (VkFormat)vp, &pp);
        PFN_vkGetPhysicalDeviceImageFormatProperties2 gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
            pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        VkImageFormatListCreateInfo qfl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2, vfl };
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT qmi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, &qfl,
            0 , VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkPhysicalDeviceImageFormatInfo2 qi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, g_linmod ? (void *)&qmi : (void *)&qfl,
            ici.format, ici.imageType, ici.tiling, ici.usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT };
        VkImageFormatProperties2 qo; memset(&qo, 0, sizeof qo); qo.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        VkResult qr = !(pp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? VK_ERROR_FORMAT_NOT_SUPPORTED
                    : gif ? gif(g_pdev, &qi, &qo) : VK_ERROR_EXTENSION_NOT_PRESENT;
        if (qr == VK_SUCCESS) { ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; ici.pNext = &fl; }
        else { nvlog("buffer texture: VkFormat %u stays single-format - its sRGB/linear view format %u is refused (linear features 0x%x, VkResult %d%s)",
                     vkfmt, vp, (unsigned)pp.linearTilingFeatures, (int)qr, gif ? "" : ", no vkGetPhysicalDeviceImageFormatProperties2"); vp = 0; }
    }
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(buffer texture)");
    out->layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    out->vkflags = (uint32_t)ici.flags; out->usage = (uint32_t)ici.usage; out->vpair = vp;
    if (!g_linmod) {
        PFN_vkGetImageSubresourceLayout gsl = (PFN_vkGetImageSubresourceLayout)pvkGetInstanceProcAddr(g_inst, "vkGetImageSubresourceLayout");
        VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }; VkSubresourceLayout got; memset(&got, 0, sizeof got);
        if (gsl) gsl(g_dev, (VkImage)out->img, &sr, &got);
        if (!gsl || got.rowPitch != row_pitch || got.offset) {
            nvlog("buffer texture: LINEAR tiling picked pitch %llu offset %llu, the app's bytesPerRow is %zu - refused",
                  (unsigned long long)got.rowPitch, (unsigned long long)got.offset, row_pitch);
            pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)out->img, &mr);
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    size_t at = b->moff + offset;
    // a buffer of unknown memory type must suit every type the image takes; pooled, placed and dedicated buffers and host
    // imports record theirs (htype). Without it RADV's image types (not its 32-bit ones) refused every pooled buffer, and
    // every buffer texture of RenderBox (Tahoe's layered icons drew as yellow squares) and CoreImage came back nil.
    const uint32_t need = b->htype ? (1u << (b->htype - 1)) : all;
    const char *why = (mr.memoryTypeBits & need) != need ? "memory types" : (mr.alignment && at % mr.alignment) ? "alignment" : NULL;
    if (why) {
        nvlog("buffer texture: refused on %s - image types 0x%x of 0x%x, bind at %zu (buffer %zu + %zu) vs alignment %llu",
              why, mr.memoryTypeBits, all, at, b->moff, offset, (unsigned long long)mr.alignment);
        pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    if (mr.size > b->size - offset)
        nvlog("buffer texture: image size %llu runs %llu B past the buffer's %zu at offset %zu (the tail of the last row, never addressed)",
              (unsigned long long)mr.size, (unsigned long long)(mr.size - (b->size - offset)), b->size, offset);
    VKCK(pvkBindImageMemory(g_dev, (VkImage)out->img, (VkDeviceMemory)b->mem, at), "vkBindImageMemory(buffer texture)");
    out->mem = b->mem; out->placed = 1; out->alloc = 0;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(buffer texture)");

    nvlog("buffer texture: %ux%u VkFormat %u pitch %zu bound at %zu (%s, align %llu, size %llu, storage %d, render %d, view pair %u)", w, h, vkfmt, row_pitch, at,
          g_linmod ? "DRM linear" : "LINEAR", (unsigned long long)mr.alignment, (unsigned long long)mr.size, storage, render, out->vpair);
    return 0;
}

typedef struct { size_t off, len; } pool_range;
typedef struct pool_block {
    struct pool_block *next; nvk_heap heap; size_t used; uint32_t nlive;
    int vram;
    pool_range *fr; uint32_t nfr, cfr;
} pool_block;
static pool_block *g_pool;
#define NVMTL_VPOOL_BLOCK (8u << 20)
static pool_block *g_vpool;
static uint64_t g_vpool_blocks;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t g_pool_align;

static size_t pool_align(void)
{
    if (g_pool_align) return g_pool_align;
    size_t a = 256;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) {
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
        if (mr.alignment > a) a = (size_t)mr.alignment;
        pvkDestroyBuffer(g_dev, b, NULL);
    }
    g_pool_align = a; return a;
}
static int pool_block_take(pool_block *blk, size_t len, size_t *off)
{
    for (uint32_t i = 0; i < blk->nfr; i++) {
        if (blk->fr[i].len >= len) {
            *off = blk->fr[i].off; blk->fr[i].off += len; blk->fr[i].len -= len;
            if (!blk->fr[i].len) blk->fr[i] = blk->fr[--blk->nfr];
            return 1;
        }
    }
    if (blk->used + len <= blk->heap.size) { *off = blk->used; blk->used += len; return 1; }
    return 0;
}
static void pool_block_give(pool_block *blk, size_t off, size_t len)
{
    if (off + len == blk->used) { blk->used = off; }
    else {
        for (uint32_t i = 0; i < blk->nfr; i++) {
            if (blk->fr[i].off + blk->fr[i].len == off) { blk->fr[i].len += len; return; }
            if (off + len == blk->fr[i].off) { blk->fr[i].off = off; blk->fr[i].len += len; return; }
        }
        if (blk->nfr == blk->cfr) { uint32_t c = blk->cfr ? blk->cfr * 2 : 64; pool_range *n = realloc(blk->fr, c * sizeof *n); if (!n) return; blk->fr = n; blk->cfr = c; }
        blk->fr[blk->nfr].off = off; blk->fr[blk->nfr].len = len; blk->nfr++;
    }
    if (!blk->nlive) { blk->used = 0; blk->nfr = 0; }
}
static int vpool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SHARED_POOL_VRAM"); on = !(e && e[0] == '0');
        if (!on) nvlog("vk: small Shared buffers stay in the system-RAM pool (NVMTL_SHARED_POOL_VRAM=0)"); }
    return on && bar1_on() && !g_bar1_off;
}
static const char *pool_place_why(int vram)
{
    if (vram) return "VRAM through BAR1";
    if (!bar1_on()) return "system RAM BY DESIGN - Shared is system RAM on a discrete GPU (batch 56; NVMTL_SHARED_VRAM=1 opts in)";
    if (g_bar1_off) return "system RAM - BAR1 REFUSED a VRAM block for this process (see the REFUSED line above)";
    return "system RAM - this request never asked for VRAM (host_visible != 2)";
}
static int vpool_heap_create(size_t size, nvk_heap *out)
{
    static uint32_t bits;
    memset(out, 0, sizeof *out);
    if (!bits) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkBuffer pb = VK_NULL_HANDLE;
        if (pvkCreateBuffer(g_dev, &bci, NULL, &pb) != VK_SUCCESS) return -1;
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, pb, &mr); pvkDestroyBuffer(g_dev, pb, NULL);
        bits = mr.memoryTypeBits; if (!bits) return -1;
    }
    int bt = bar1_memtype(bits, size); if (bt < 0) return -1;
    VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, size, (uint32_t)bt };
    VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
    VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
    VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
    if (r2 != VK_SUCCESS || !bp) {
        if (r1 == VK_SUCCESS && r2 == VK_SUCCESS) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("buffer pool: VRAM block REFUSED (alloc %d, map %d) at %zu BAR bytes - small Shared buffers take system RAM for this process", r1, r2, g_bar1_bytes);
        return -1; }
    out->mem = bm; out->map = bp; out->size = size; out->memtype = (uint32_t)bt; out->host_visible = 1;
    g_alloc_bytes += size; g_bar1_bytes += size;
    return 0;
}
static int pool_buffer_create_in(int vram, size_t size, nvk_buffer *out)
{
    size_t al = pool_align(), len = (size + al - 1) / al * al; if (!len) len = al;
    pthread_mutex_lock(&g_pool_lock);
    pool_block **head = vram ? &g_vpool : &g_pool;
    pool_block *blk = *head; size_t off = 0; int got = 0;
    for (; blk; blk = blk->next) if (pool_block_take(blk, len, &off)) { got = 1; break; }
    if (!got) {
        // Every block is wired system memory, and each Metal process took a whole 32 MiB one for its first small buffer:
        // ~50 GPU clients held over 1 GiB that way while the Mac ran out of memory (10-26). Blocks start at 4 MiB and
        // double the pool each time, so a busy process still reaches the cap in a few steps.
        size_t have = 0; for (pool_block *p = *head; p; p = p->next) have += p->heap.size;
        const size_t cap = vram ? NVMTL_VPOOL_BLOCK : NVMTL_POOL_BLOCK, bs = have < NVMTL_POOL_FIRST ? NVMTL_POOL_FIRST : have > cap ? cap : have;
        pool_block *nb = calloc(1, sizeof *nb);
        if (!nb || (vram ? vpool_heap_create(bs, &nb->heap) : nvmtl_vk_heap_create(bs, 1, &nb->heap))) { free(nb); pthread_mutex_unlock(&g_pool_lock); return -1; }
        nb->vram = vram; nb->next = *head; *head = nb; g_pool_blocks++; if (vram) g_vpool_blocks++;
        nvlog("buffer pool: block #%llu mapped (%zu MiB, %s; %llu VRAM blocks, memory type %u); %llu pooled buffers live in %llu bytes of ranges",
              (unsigned long long)g_pool_blocks, nb->heap.size >> 20, pool_place_why(vram), (unsigned long long)g_vpool_blocks,
              nb->heap.memtype, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
        blk = nb; if (!pool_block_take(blk, len, &off)) { pthread_mutex_unlock(&g_pool_lock); return -1; }
    }
    blk->nlive++; g_pool_live++; g_pool_bytes += len;
    pthread_mutex_unlock(&g_pool_lock);
    nvk_buffer pb; memset(&pb, 0, sizeof pb);
    if (nvmtl_vk_buffer_create_placed(size, &blk->heap, off, &pb)) {
        pthread_mutex_lock(&g_pool_lock); blk->nlive--; g_pool_live--; g_pool_bytes -= len; pool_block_give(blk, off, len); pthread_mutex_unlock(&g_pool_lock);
        return -1;
    }
    *out = pb; out->pool = blk; out->poff = off; out->alloc = len; out->size = size;
    if (!out->map && blk->heap.map) out->map = (uint8_t *)blk->heap.map + off;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    return 0;
}
static int pool_buffer_create(size_t size, nvk_buffer *out) { return pool_buffer_create_in(0, size, out); }
static void pool_buffer_release(nvk_buffer *b)
{
    pool_block *blk = (pool_block *)b->pool; if (!blk) return;
    pthread_mutex_lock(&g_pool_lock);
    blk->nlive--; g_pool_live--; g_pool_bytes -= b->alloc;
    pool_block_give(blk, b->poff, b->alloc);
    if (!blk->nlive) {
        pool_block **head = blk->vram ? &g_vpool : &g_pool;
        uint32_t empties = 0; for (pool_block *p = *head; p; p = p->next) if (!p->nlive) empties++;
        if (empties > NVMTL_POOL_KEEP) {
            pool_block **pp = head; while (*pp && *pp != blk) pp = &(*pp)->next;
            if (*pp) { *pp = blk->next; const size_t hs = blk->heap.size; const int v = blk->vram;
                nvmtl_vk_heap_destroy(&blk->heap); free(blk->fr); free(blk); g_pool_blocks--;
                if (v) { g_vpool_blocks--; g_bar1_bytes -= hs; } }
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    b->pool = NULL;
}

int nvmtl_vk_image_placed_fits(const nvk_image *img, size_t len)
{
    if (g_state != 1 || !img || !img->img) return 0;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)img->img, &mr);
    if ((size_t)mr.size <= len) return 1;
    nvlog("vk: placed image %ux%u fmt %u needs %llu B but its range is %zu B - REFUSED (the size query answered for a different image)",
          img->w, img->h, img->fmt, (unsigned long long)mr.size, len);
    return 0;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_placed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->mtl_type = mtl_type; out->layers = layers;
    int compressed = 0;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; compressed = 1; } }
    const VkImageType imgType = mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    const VkImageCreateFlags baseFlags = (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    const VkImageUsageFlags baseUsage = (compressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const int directSt = (!a8 && !compressed && storage) ? nvmtl_vk_format_is_storage(vkfmt) : 0;
    const uint32_t srgbTwin = (!directSt && !a8 && !compressed && storage) ? nvmtl_srgb_linear_twin(vkfmt) : 0u;
    const int twinSt = srgbTwin ? nvmtl_vk_format_is_storage(srgbTwin) : 0;
    const int extSt = (srgbTwin && twinSt)
        ? nvmtl_vk_srgb_extended_storage_ok(fmt, (VkFormat)srgbTwin, imgType, baseUsage | VK_IMAGE_USAGE_STORAGE_BIT, baseFlags)
        : 0;
    nvmtl_srgb_storage_plan stPlan;
    nvmtl_srgb_storage_decide(vkfmt, storage, a8, compressed, 1u, 0, directSt, twinSt, extSt, &stPlan);
    storage = stPlan.enable_storage;
    out->storage = storage ? 1u : 0u;
    VkFormat fmtList[2] = { (VkFormat)stPlan.format_list[0], (VkFormat)stPlan.format_list[1] };
    VkImageFormatListCreateInfo flci = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2u, fmtList };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, stPlan.needs_format_list ? &flci : NULL,
        baseFlags | (stPlan.needs_extended_usage ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0), imgType,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        baseUsage | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    if (stPlan.needs_format_list) out->vpair = stPlan.storage_view_fmt;
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0;
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewUsageCreateInfo primaryUci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
        (VkImageUsageFlags)((out->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT)
            | ((out->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0)) };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, stPlan.primary_view_strip_storage ? &primaryUci : NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed)");
    if (stPlan.needs_separate_storage_view) {
        VkImageViewUsageCreateInfo storageUci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
        VkImageViewCreateInfo svci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &storageUci, 0, out->img, viewType,
            (VkFormat)stPlan.storage_view_fmt, { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
        VKCK(nvmtl_opaque_CreateImageView(g_dev, &svci, NULL, &out->storage_view), "vkCreateImageView(placed srgb storage)");
    }

    return 0;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_depth_create_ex_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_depth_create_ex_placed_lifetime_body(w, h, vkfmt, aspect, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = 4; out->mtl_type = 2; out->layers = 1;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        NVMTL_DEPTH_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed depth image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed depth)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed depth)");
    return 0;
}
int nvmtl_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size ? size : 1, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &b), "vkCreateBuffer(size query)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); pvkDestroyBuffer(g_dev, b, NULL);
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}
static int nvmtl_vk_image_size_align_uncached(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    if (!layers) layers = 1;
    uint32_t qbw = 1, qbh = 1, qbb = 0; int compressed = nvmtl_vk_format_block(vkfmt, &qbw, &qbh, &qbb);
    const VkImageType imgType = (!depth_attachment && mtl_type == 7) ? VK_IMAGE_TYPE_3D : (!depth_attachment && mtl_type < 2) ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    const VkImageCreateFlags baseFlags = (!depth_attachment && (mtl_type == 5 || mtl_type == 6)) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    const VkImageUsageFlags colorBaseUsage = (compressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    nvmtl_srgb_storage_plan stPlan;
    memset(&stPlan, 0, sizeof stPlan);
    if (!depth_attachment && !compressed && storage) {
        const int directSt = nvmtl_vk_format_is_storage(vkfmt);
        const uint32_t srgbTwin = !directSt ? nvmtl_srgb_linear_twin(vkfmt) : 0u;
        const int twinSt = srgbTwin ? nvmtl_vk_format_is_storage(srgbTwin) : 0;
        const int extSt = (srgbTwin && twinSt)
            ? nvmtl_vk_srgb_extended_storage_ok((VkFormat)vkfmt, (VkFormat)srgbTwin, imgType, colorBaseUsage | VK_IMAGE_USAGE_STORAGE_BIT, baseFlags)
            : 0;
        nvmtl_srgb_storage_decide(vkfmt, storage, 0, compressed, 1u, 0, directSt, twinSt, extSt, &stPlan);
    }
    storage = stPlan.enable_storage;
    VkFormat fmtList[2] = { (VkFormat)stPlan.format_list[0], (VkFormat)stPlan.format_list[1] };
    VkImageFormatListCreateInfo flci = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2u, fmtList };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, stPlan.needs_format_list ? &flci : NULL,
        baseFlags | (stPlan.needs_extended_usage ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0), imgType,
        (VkFormat)vkfmt, { w, h, (!depth_attachment && mtl_type == 7) ? layers : 1 }, depth_attachment ? 1 : mips, (depth_attachment || mtl_type == 7) ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        depth_attachment ? NVMTL_DEPTH_USAGE
                         : (colorBaseUsage | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (!depth_attachment) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (!depth_attachment && nvmtl_vk_cube_compat(mtl_type, w, h, layers))
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (!depth_attachment && ici.imageType == VK_IMAGE_TYPE_3D && (ici.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici.format, ici.usage))
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VKCK(nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im), "vkCreateImage(size query)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); pvkDestroyImage(g_dev, im, NULL);
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}

typedef struct {
    VkDevice dev;
    uint32_t key[8];
    size_t size, align;
    int valid;
} nvmtl_sizequery_entry;
static nvmtl_sizequery_entry nvmtl_sizequeries[256];
static unsigned nvmtl_sizequery_next;
static pthread_mutex_t nvmtl_sizequery_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long g_sq_hit, g_sq_miss;
int nvmtl_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    const uint32_t key[8] = {w, h, vkfmt, mips, mtl_type, layers,
                            (uint32_t)depth_attachment, (uint32_t)storage};
    const char *disable = getenv("NVMTL_NO_SIZEQUERY_CACHE");
    const int enabled = !(disable && disable[0] && disable[0] != '0');
    if (enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        for (unsigned i = 0; i < 256; ++i) {
            const nvmtl_sizequery_entry *e = &nvmtl_sizequeries[i];
            if (e->valid && e->dev == g_dev && !memcmp(e->key, key, sizeof key)) {
                *out_size = e->size; *out_align = e->align;
                pthread_mutex_unlock(&nvmtl_sizequery_lock);
                unsigned long hn = ++g_sq_hit;
                if (!(hn & (hn - 1))) nvlog("sizequery: HIT %ux%u fmt %u -> %zu/%zu [%lu hit, %lu miss]", w, h, vkfmt, *out_size, *out_align, hn, (unsigned long)g_sq_miss);
                return 0;
            }
        }
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    const int rc = nvmtl_vk_image_size_align_uncached(w, h, vkfmt, mips, mtl_type,
                      layers, depth_attachment, storage, out_size, out_align);
    unsigned long mn = ++g_sq_miss;
    if (!(mn & (mn - 1))) nvlog("sizequery: %s %ux%u fmt %u rc %d [%lu hit, %lu miss]", enabled ? "miss" : "OFF", w, h, vkfmt, rc, (unsigned long)g_sq_hit, mn);
    if (!rc && enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        nvmtl_sizequery_entry *e = &nvmtl_sizequeries[nvmtl_sizequery_next++ % 256];
        e->dev = g_dev; memcpy(e->key, key, sizeof key);
        e->size = *out_size; e->align = *out_align; e->valid = 1;
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    return rc;
}

/* Texture-to-texture copy with a depth range. A 3D image keeps its depth in ->layers; a Metal copy into or out of a 3D texture names
   the plane with origin.z and the plane count with size.depth (slice must be 0). WAS: z and depth were dropped, so every plane of a
   3D destination landed on plane 0 (Factorio builds its night colour-grading LUT, a 16x16x16 3D texture, from sixteen 16x16 copies). */
int nvmtl_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
                                 nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz,
                                 uint32_t w, uint32_t h, uint32_t depth)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    if (!depth) depth = 1;
    const int s3 = src && src->mtl_type == 7, d3 = dst && dst->mtl_type == 7;
    if (!c || !src || !dst || !w || !h || src->fmt != dst->fmt
        || (src->samples ? src->samples : 1) != (dst->samples ? dst->samples : 1)
        || ss >= (src->layers ? src->layers : 1) || ds >= (dst->layers ? dst->layers : 1)
        || sl >= (src->mips ? src->mips : 1) || dl >= (dst->mips ? dst->mips : 1)) {
        nvlog("copy_image_sub: incompatible format/sample count or invalid subresource");
        return -1;
    }
    const uint32_t sw = nvmtl_lvl(src->w, sl), sh = nvmtl_lvl(src->h, sl);
    const uint32_t dw = nvmtl_lvl(dst->w, dl), dh = nvmtl_lvl(dst->h, dl);
    if (sx > sw || w > sw - sx || sy > sh || h > sh - sy
        || dx > dw || w > dw - dx || dy > dh || h > dh - dy) {
        nvlog("copy_image_sub: region outside selected mip extent");
        return -1;
    }
    {   /* planes: a 3D image has nvmtl_lvl(layers, level) of them; a 2D image only plane 0 */
        const uint32_t sd = s3 ? nvmtl_lvl(src->layers ? src->layers : 1, sl) : 1u, dd = d3 ? nvmtl_lvl(dst->layers ? dst->layers : 1, dl) : 1u;
        if ((s3 ? (sz > sd || depth > sd - sz) : (sz != 0 || (!d3 && depth != 1)))
            || (d3 ? (dz > dd || depth > dd - dz) : (dz != 0 || (!s3 && depth != 1)))) {
            nvlog("copy_image_sub: depth range z %u/%u +%u is outside the 3D extent (%u / %u planes)", sz, dz, depth, sd, dd);
            return -1;
        }
    }

    const VkImageAspectFlags aspects = nvmtl_barrier_aspect(src);
    VkImageCopy regions[2]; uint32_t count = 0;
    for (VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
         aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; aspect <<= 1) {
        if (!(aspects & aspect)) continue;
        /* Vulkan: a 3D image uses base layer 0 / layer count 1 and offset.z; a 2D side of a 2D<->3D copy carries the plane count as its layerCount */
        regions[count++] = (VkImageCopy){ { aspect, sl, s3 ? 0u : ss, s3 ? 1u : (d3 ? depth : 1u) }, { (int32_t)sx, (int32_t)sy, s3 ? (int32_t)sz : 0 },
                                         { aspect, dl, d3 ? 0u : ds, d3 ? 1u : (s3 ? depth : 1u) }, { (int32_t)dx, (int32_t)dy, d3 ? (int32_t)dz : 0 },
                                         { w, h, depth } };
    }
    nvmtl_vk_cmd_barrier(c);
    img_to(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_to(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    pvkCmdCopyImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   (VkImage)dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
    img_to(c, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
int nvmtl_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                                nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    if (!NVMTL_CMD_CB_READY(c)) return -1;
    return nvmtl_vk_cmd_copy_image_sub3(c, src, sl, ss, sx, sy, 0, dst, dl, ds, dx, dy, 0, w, h, 1);
}
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    nvk_image format_image = {.fmt = vkfmt};
    return nvmtl_vk_image_view_create_range_aspect(img, vkfmt, a8, nvmtl_copy_aspect(&format_image), baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, out_view);
}
int nvmtl_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    if (!img || !out_view || nvmtl_vk_init()) return -1;
    nvk_image format_image = {.fmt = vkfmt};
    if (!aspect || (aspect & ~nvmtl_barrier_aspect(&format_image))) return -1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (baseLevel >= mips || baseLayer >= layers) return -1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    if (levelCount > mips - baseLevel) { nvlog("image_view_create(range): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, mips); return -1; }
    if (layerCount > layers - baseLayer) { nvlog("image_view_create(range): slices [%u,%u) is outside the %u slice(s)", baseLayer, baseLayer + layerCount, layers); return -1; }
    VkImageViewType vt;
    switch (mtl_view_type) {
        case 0: vt = VK_IMAGE_VIEW_TYPE_1D; break;
        case 1: vt = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case 2: vt = VK_IMAGE_VIEW_TYPE_2D; if (layerCount != 1) { nvlog("image_view_create(range): a 2D view of %u slices", layerCount); return -1; } break;
        case 3: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case 4: vt = VK_IMAGE_VIEW_TYPE_2D; if ((img->mtl_type != 4 && img->mtl_type != 8) || layerCount != 1 || baseLevel != 0 || levelCount != 1) { nvlog("image_view_create(range): a multisample view of a %u-typed image / %u slices", img->mtl_type, layerCount); return -1; } break;
        case 8: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; if (img->mtl_type != 8 || baseLevel != 0 || levelCount != 1) return -1; break;
        case 5: vt = VK_IMAGE_VIEW_TYPE_CUBE; if (layerCount != 6) { nvlog("image_view_create(range): a cube view of %u slices", layerCount); return -1; } break;
        case 6: vt = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; if (layerCount % 6) { nvlog("image_view_create(range): a cube-array view of %u slices", layerCount); return -1; } break;
        case 7: vt = VK_IMAGE_VIEW_TYPE_3D; if (img->mtl_type != 7) { nvlog("image_view_create(range): a 3D view of a non-3D image"); return -1; } layerCount = 1; break;
        default: nvlog("image_view_create(range): view textureType %u is not carried", mtl_view_type); return -1;
    }
    VkComponentMapping swz = a8 ? (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R }
                                : (VkComponentMapping){ 0, 0, 0, 0 };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, swz,
        { (VkImageAspectFlags)aspect, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(range)");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(range)");
    *out_view = v;
    return 0;
}

static void nvmtl_destroy_pipe_once(VkPipeline *seen, uint32_t *nseen, uint32_t cap, VkPipeline h)
{
    if (!h) return;
    for (uint32_t i = 0; i < *nseen; i++) if (seen[i] == h) return;
    if (*nseen < cap) seen[(*nseen)++] = h;
    pvkDestroyPipeline(g_dev, h, NULL);
}
void nvmtl_vk_pipeline_destroy(nvk_pipeline *p)
{
    if (!p || !g_dev) return;
    VkPipeline seen[64]; uint32_t nseen = 0;
    pthread_mutex_lock(&g_var_lock);
    for (uint32_t i = 0; i < p->nvar; i++) nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->var[i].pipe);
    free(p->var); p->var = NULL; p->nvar = p->capvar = 0;
    pthread_mutex_unlock(&g_var_lock);
    nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->pipe);
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *safe = (nvk_pipeline *)p->ag_safe; p->ag_safe = NULL;
    pthread_mutex_unlock(&g_ag_lock);
    if (safe) { nvmtl_vk_pipeline_destroy(safe); free(safe); }
    pthread_mutex_lock(&g_rpv_lock);
    for (uint32_t i = 1; i < 4; i++) if (p->rpv[i] && p->rpv[i] != p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpv[i], NULL);
    for (uint32_t i = 0; i < p->nrpx; i++) if (p->rpx[i] && p->rpx[i] != p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpx[i], NULL);
    free(p->rpx); free(p->rpxk); p->rpx = NULL; p->rpxk = NULL; p->nrpx = p->crpx = 0;
    if (p->shape_identity) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < g_nsrp; i++) {
            if (g_srp[i].identity == p->shape_identity) { if (g_srp[i].rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)g_srp[i].rp, NULL); }
            else g_srp[w++] = g_srp[i];
        }
        g_nsrp = w;
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (p->rp) pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rp, NULL);
    if (p->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)p->mod, NULL);
    if (p->layout) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)p->layout, NULL);
    free(p->ag_src);
    nvmtl_pipeline_native_free(p);
    memset(p, 0, sizeof *p);
    static _Atomic unsigned long long freed;
    const unsigned long long k = atomic_fetch_add(&freed, 1) + 1;
    if (!(k & (k - 1))) nvlog("psofree: %llu pipeline state(s) freed after their last command buffer completed", k);
}

/* ---- Item 166: opt-in G1a native render offscreen commit bridge --------------------------------------------- */

typedef struct {
    nvmtl_phxn_c *tc;
    nvmtl_drv_done_ctx *done;
    uint32_t bo_handles[16];
    uint32_t n_bos;
    int submitted;
    /* Wave 14 W14-NM2: cross-stage Metal event sync for G2 IP_GFX submissions. */
    nvmtl_native_event *wait_event;
    uint64_t wait_value;
    nvmtl_native_event *signal_event;
    uint64_t signal_value;
    /* Wave 17 W17-NM1: optional chained native MEC blit segment (Render G2 -> Blit split). */
    nvmtl_render_chain *chain;
    const nvmtl_blit_plan *chain_plan;
    nvmtl_blit_submit_ctx chain_blit;
    int chain_blit_armed;
} nvmtl_render_io_ctx;

static void nvmtl_render_io_track_bo(nvmtl_render_io_ctx *c, uint32_t handle)
{
    if (!c || !handle) return;
    if (c->n_bos < 16u) c->bo_handles[c->n_bos++] = handle;
    else if (c->tc) (void)nvmtl_phxn_c_bo_free(c->tc, handle);
}

static void nvmtl_render_io_free_bos(nvmtl_render_io_ctx *c)
{
    if (!c || !c->tc) return;
    for (uint32_t i = 0; i < c->n_bos; i++) {
        if (c->bo_handles[i]) (void)nvmtl_phxn_c_bo_free(c->tc, c->bo_handles[i]);
        c->bo_handles[i] = 0u;
    }
    c->n_bos = 0u;
}

static void nvmtl_drv_done_ctx_discard(nvmtl_drv_done_ctx *c)
{
    if (!c) return;
    if (c->signal_metal) CFRelease(c->signal_metal);
    c->signal_metal = NULL;
    const int heap = c->heap;
    const int idx = c->pool_idx;
    if (heap) free(c);
    else if (idx >= 0 && idx < NVMTL_DRV_DONE_POOL) __atomic_store_n(&g_native_done_used[idx], 0, __ATOMIC_RELEASE);
}

static int nvmtl_render_io_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    nvmtl_render_io_ctx *c = (nvmtl_render_io_ctx *)ctx;
    if (!c || !c->done || !g_native_async || !isa || !out_va || dwords == 0u) return -1;
    uint64_t va = 0ull;
    if (nvmtl_native_async_register_shader(g_native_async, isa, dwords, &va) != 0) return -1;
    *out_va = va;
    return 0;
}

/* Wave 12 W12-NM2 + Wave 13 W13-NM1: fill a host-mapped native VMID-B BO with a repeated pattern.
 *
 * Used for MTLLoadActionClear on a G2 depth/stencil attachment. G2 programs the DB with HTILE off, so the
 * plane has to be cleared by writing it. DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE must NOT
 * be used for this: on GFX11 those bits switch the DB into its clear-pass mode and override the normal
 * depth/stencil test/write path of every draw (Mesa RADV never sets them; radeonsi enables them only around
 * a single blitter clear draw and clears them immediately after). The G2 surface BOs are allocated
 * CPU-mapped and coherent (nvmtl_vk_native_buf_create_g2_surface), so the clear is a host fill of the mapping.
 *
 * A cleared plane holds one repeated element, so writing the pattern across the whole span is invariant under
 * the SW_64KB_Z_X element permutation. The mapping is marked native-authoritative afterwards so the next
 * submission's acquire does not overwrite it from the (unrelated) RADV fallback mapping. */
static int nvmtl_render_io_fill_native(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                                       uint32_t elem_bytes, uint32_t pattern)
{
    nvmtl_render_io_ctx *c = (nvmtl_render_io_ctx *)ctx;
    if (!c || !native_buf || bytes == 0ull) return -1;
    /* Item 275: native G2 writes to a Private mirror are forbidden (A is authoritative). */
    if (nvmtl_vk_native_buf_is_g2_private(native_buf)) {
        (void)nvmtl_vk_native_buf_touch(native_buf);
        return -1;
    }
    /* Item 287: native G2 writes to a Managed snapshot mirror are forbidden (B is read-only). */
    if (nvmtl_vk_native_buf_is_g2_managed(native_buf)) {
        (void)nvmtl_vk_native_buf_touch(native_buf);
        return -1;
    }
    if (elem_bytes != 1u && elem_bytes != 2u && elem_bytes != 4u) return -1;
    if ((byte_offset % elem_bytes) != 0ull || (bytes % elem_bytes) != 0ull) return -1;
    uint8_t *host = (uint8_t *)nvmtl_vk_native_buf_host(native_buf);
    const uint64_t size = nvmtl_vk_native_buf_size(native_buf);
    if (!host || size == 0ull || byte_offset > size || bytes > size - byte_offset) return -1;

    uint8_t *dst = host + byte_offset;
    const uint64_t elems = bytes / elem_bytes;
    if (elem_bytes == 1u) {
        memset(dst, (int)(pattern & 0xFFu), (size_t)elems);
    } else if (elem_bytes == 2u) {
        for (uint64_t i = 0ull; i < elems; i++) {
            dst[i * 2ull + 0ull] = (uint8_t)(pattern & 0xFFu);
            dst[i * 2ull + 1ull] = (uint8_t)((pattern >> 8) & 0xFFu);
        }
    } else {
        for (uint64_t i = 0ull; i < elems; i++) {
            dst[i * 4ull + 0ull] = (uint8_t)(pattern & 0xFFu);
            dst[i * 4ull + 1ull] = (uint8_t)((pattern >> 8) & 0xFFu);
            dst[i * 4ull + 2ull] = (uint8_t)((pattern >> 16) & 0xFFu);
            dst[i * 4ull + 3ull] = (uint8_t)((pattern >> 24) & 0xFFu);
        }
    }
    nvmtl_vk_native_buf_touch(native_buf);
    return 0;
}

static int nvmtl_render_io_alloc_scratch(void *ctx, uint32_t bytes_per_wave, uint32_t waves,
                                         uint64_t *out_va, uint32_t *out_bytes)
{
    nvmtl_render_io_ctx *c = (nvmtl_render_io_ctx *)ctx;
    if (!c || !c->tc || bytes_per_wave == 0u || waves == 0u || !out_va || !out_bytes) return -1;
    uint64_t total = (uint64_t)bytes_per_wave * (uint64_t)waves;
    total = (total + 4095ull) & ~4095ull;
    if (total == 0ull || total > (uint64_t)UINT32_MAX) return -1;
    uint32_t h = 0u;
    uint64_t va = 0ull, got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(c->tc, total, 256u, 0u, 0, &h, &va, &got)) return -1;
    if (got < total || (va & 255ull) != 0ull) {
        (void)nvmtl_phxn_c_bo_free(c->tc, h);
        return -1;
    }
    nvmtl_render_io_track_bo(c, h);
    *out_va = va;
    *out_bytes = (uint32_t)got;
    return 0;
}

/* Wave 17B (Item 269): read-only host mapping of a VMID-B native buffer for vertex-format conversion
 * staging (the encode path copies converted records into the aux slot; it never mutates the source VBO,
 * so coherency state is untouched). */
static void *nvmtl_render_io_native_buf_host(void *ctx, void *native_buf)
{
    (void)ctx;
    return native_buf ? nvmtl_vk_native_buf_host(native_buf) : NULL;
}

static int nvmtl_render_io_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                                     const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                                     uint64_t *out_seqno)
{
    nvmtl_render_io_ctx *c = (nvmtl_render_io_ctx *)ctx;
    if (!c || !c->done || !g_native_async || !ib || dwords < 2u) return -1;
    if (c->n_bos > 16u) return -1;
    /* Transfer BO ownership to the retirement context BEFORE submitting: the callback may run immediately. */
    c->done->n_render_bos = 0u;
    for (uint32_t i = 0; i < c->n_bos; i++) c->done->render_bo_handles[c->done->n_render_bos++] = c->bo_handles[i];
    uint64_t seqno = 0ull;
    if (c->chain && c->chain_plan && c->chain_blit_armed) {
        /* Wave 17 W17-NM1: enqueue the render IB (IP_GFX) and the prepared native MEC blit IB (IP_COMPUTE)
         * atomically. The blit slot waits on the internal chain event, signaled from the render retirement
         * callback on the retirement thread, so it can never run before the render retires. */
        uint64_t seq2 = 0ull;
        const nvmtl_pm4_status st = nvmtl_native_async_submit_raw_ib_chain(
            g_native_async,
            ib, (size_t)dwords, poison_va, poison_size, n_poison, NVMTL_PM4_IP_GFX,
            c->wait_event, c->wait_value, c->signal_event, c->signal_value,
            nvmtl_drv_done_trampoline, c->done,
            c->chain_plan->ib, c->chain_plan->ib_dwords, c->chain_plan->p_va, c->chain_plan->p_sz,
            c->chain_plan->n_poison, NVMTL_PM4_IP_COMPUTE,
            &c->chain->ev, 1ull,
            c->chain_blit.sig_slot ? &c->chain_blit.sig_slot->ev : NULL,
            c->chain_blit.sig_slot ? c->chain_blit.signal_value : 0ull,
            nvmtl_drv_done_trampoline, c->chain_blit.ctx,
            &seqno, &seq2);
        if (st != NVMTL_PM4_OK) {
            c->done->n_render_bos = 0u;
            return -1;
        }
        c->n_bos = 0u;
        c->submitted = 1;
        if (out_seqno) *out_seqno = seqno;
        return 0;
    }
    const nvmtl_pm4_status st = nvmtl_native_async_submit_raw_ib_ip(
        g_native_async, ib, (size_t)dwords, poison_va, poison_size, n_poison,
        c->wait_event, c->wait_value, c->signal_event, c->signal_value,
        nvmtl_drv_done_trampoline, c->done,
        NVMTL_PM4_IP_GFX, &seqno);
    if (st != NVMTL_PM4_OK) {
        /* Submission refused: async did not consume `done`; keep BO handles in c for caller cleanup. */
        c->done->n_render_bos = 0u;
        return -1;
    }
    c->n_bos = 0u;
    c->submitted = 1;
    if (out_seqno) *out_seqno = seqno;
    return 0;
}

int nvmtl_vk_native_render_commit(nvmtl_g1_runtime_capture *cap, nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!cap) {
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_NULL_OR_MALFORMED);
        return -1;
    }
    pthread_mutex_lock(&g_native_drv_lock);
    if (!nvmtl_vk_native_render_optin_process()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_GATE_DISABLED);
        return -1;
    }
    if (!nvmtl_vk_native_ensure_open()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }

    nvmtl_drv_done_ctx *done = nvmtl_drv_done_ctx_alloc();
    if (!done) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_NULL_OR_MALFORMED);
        return -1;
    }
    done->fn = on_complete;
    done->user = user;

    nvmtl_render_io_ctx ioctx;
    memset(&ioctx, 0, sizeof ioctx);
    ioctx.tc = g_native_phxn;
    ioctx.done = done;

    /* Mandatory GFX11 SPI attribute ring BO (high window, 64 KiB aligned, 768 KiB on Phoenix). */
    uint32_t h = 0u;
    uint64_t va = 0ull, got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_ATTR_RING_DEFAULT_BYTES, NVMTL_G1_ATTR_RING_ALIGN,
                               0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_ATTR_RING_DEFAULT_BYTES || (va & (NVMTL_G1_ATTR_RING_ALIGN - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    const uint64_t attr_va = va;
    const uint32_t attr_bytes = (uint32_t)got;
    nvmtl_render_io_track_bo(&ioctx, h);

    /* Set-0 T#/S# descriptor table BO (high window, 64B-aligned slots, CPU mapped). */
    h = 0u; va = 0ull; got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES, 256u, 0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_RUNTIME_SET0_SLOT_BYTES || (va & (NVMTL_G1_RUNTIME_SET0_SLOT_BYTES - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    void *set0_cpu = nvmtl_phxn_c_bo_cpu_map(g_native_phxn, h);
    if (!set0_cpu) {
        (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    const uint64_t set0_va = va;
    const size_t set0_cap = (size_t)(got < NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES ? got : NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES);
    nvmtl_render_io_track_bo(&ioctx, h);

    /* Acquire zero-copy native backing references so RADV/CPU writers synchronize before the GPU reads/writes. */
    const uint32_t n_nb = nvmtl_g1_runtime_capture_native_buf_count(cap);
    if (n_nb > NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    for (uint32_t i = 0; i < n_nb; i++) {
        void *nb = NULL;
        if (nvmtl_g1_runtime_capture_native_buf_at(cap, i, &nb, NULL, NULL) != 0 || !nb) continue;
        nvmtl_vk_native_buf_acquire(nb);
        done->native_bufs[done->n_native_bufs++] = nb;
    }
    /* Wave 16 W16-NM3: fail closed on a desynchronized VMID-B plane (see the G2 commit path). */
    for (uint32_t i = 0; i < done->n_native_bufs; i++) {
        if (!nvmtl_vk_native_buf_is_coherent(done->native_bufs[i])) {
            nvmtl_vk_g2_desync_reject_log("g1_commit", i, done->native_bufs[i], NULL, 0u, 0);
            nvmtl_render_io_free_bos(&ioctx);
            for (uint32_t k = 0; k < done->n_native_bufs; k++)
                nvmtl_vk_native_buf_release(done->native_bufs[k], 0);
            done->n_native_bufs = 0u;
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_vk_native_coh_note_desync_reject();
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
            return -1;
        }
    }

    /* Retain any selector-23 IOSurface VMID-B leases pinned by the capture across async GPU flight. */
    const uint32_t n_il = nvmtl_g1_runtime_capture_iosurface_lease_count(cap);
    if (n_il > NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES) {
        nvmtl_render_io_free_bos(&ioctx);
        for (uint32_t i = 0; i < done->n_native_bufs; i++)
            nvmtl_vk_native_buf_release(done->native_bufs[i], 0);
        done->n_native_bufs = 0u;
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    for (uint32_t i = 0; i < n_il; i++) {
        nvmtl_iosurface_vmidb_cache *ic = NULL;
        nvmtl_iosurface_vmidb_lease il;
        memset(&il, 0, sizeof il);
        if (nvmtl_g1_runtime_capture_iosurface_lease_at(cap, i, &ic, &il) != 0 || !ic || il.entry_id == 0ull)
            continue;
        if (nvmtl_iosurface_vmidb_retain(ic, &il) != NVMTL_IOSURF_VMIDB_OK) {
            for (uint32_t k = 0; k < done->n_iosurf_leases; k++)
                nvmtl_iosurface_vmidb_release(done->iosurf_caches[k], &done->iosurf_leases[k]);
            done->n_iosurf_leases = 0u;
            nvmtl_render_io_free_bos(&ioctx);
            for (uint32_t k = 0; k < done->n_native_bufs; k++)
                nvmtl_vk_native_buf_release(done->native_bufs[k], 0);
            done->n_native_bufs = 0u;
            nvmtl_drv_done_ctx_discard(done);
            pthread_mutex_unlock(&g_native_drv_lock);
            nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_NO_VMIDB_VA);
            return -1;
        }
        done->iosurf_caches[done->n_iosurf_leases] = ic;
        done->iosurf_leases[done->n_iosurf_leases] = il;
        done->n_iosurf_leases++;
    }

    nvmtl_g1_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = nvmtl_render_io_register_isa;
    io.alloc_scratch = nvmtl_render_io_alloc_scratch;
    io.alloc_zero_bo = NULL;
    io.submit_ib = nvmtl_render_io_submit_ib;
    io.ctx = &ioctx;
    io.attr_ring_va = attr_va;
    io.attr_ring_bytes = attr_bytes;
    io.set0_va = set0_va;
    io.set0_cpu_buf = set0_cpu;
    io.set0_cap = set0_cap;
    io.fence_va = 0ull;
    io.fence_seq = 0ull;

    nvmtl_g1_runtime_submit_result res;
    const int rc = nvmtl_g1_runtime_encode_and_submit(cap, &io, &res);
    if (ioctx.submitted) {
        /* Submission succeeded (or is in flight); done owns all render BOs and native references. */
        pthread_mutex_unlock(&g_native_drv_lock);
        return 0;
    }
    if (rc == 0) {
        /* Defensive: encode reported success without submitting. */
        nvmtl_render_io_free_bos(&ioctx);
        for (uint32_t i = 0; i < done->n_iosurf_leases; i++)
            nvmtl_iosurface_vmidb_release(done->iosurf_caches[i], &done->iosurf_leases[i]);
        done->n_iosurf_leases = 0u;
        for (uint32_t i = 0; i < done->n_native_bufs; i++)
            nvmtl_vk_native_buf_release(done->native_bufs[i], 0);
        done->n_native_bufs = 0u;
        nvmtl_drv_done_ctx_discard(done);
        pthread_mutex_unlock(&g_native_drv_lock);
        return -1;
    }
    /* Nothing was submitted: free render BOs, release native references, recycle completion context. */
    nvmtl_render_io_free_bos(&ioctx);
    for (uint32_t i = 0; i < done->n_iosurf_leases; i++)
        nvmtl_iosurface_vmidb_release(done->iosurf_caches[i], &done->iosurf_leases[i]);
    done->n_iosurf_leases = 0u;
    for (uint32_t i = 0; i < done->n_native_bufs; i++)
        nvmtl_vk_native_buf_release(done->native_bufs[i], 0);
    done->n_native_bufs = 0u;
    nvmtl_drv_done_ctx_discard(done);
    pthread_mutex_unlock(&g_native_drv_lock);
    return -1;
}

/* ---- Item 171: opt-in G2 3D native render offscreen commit bridge ------------------------------------------- */

static void nvmtl_g2_bridge_release_refs(nvmtl_drv_done_ctx *done)
{
    if (!done) return;
    for (uint32_t i = 0; i < done->n_iosurf_leases; i++) {
        if (done->iosurf_caches[i] && done->iosurf_leases[i].entry_id != 0ull)
            nvmtl_iosurface_vmidb_release(done->iosurf_caches[i], &done->iosurf_leases[i]);
    }
    done->n_iosurf_leases = 0u;
    for (uint32_t i = 0; i < done->n_native_bufs; i++)
        nvmtl_vk_native_buf_release(done->native_bufs[i], 0);
    done->n_native_bufs = 0u;
}

static int nvmtl_vk_pending_has(void *const *arr, uint32_t n, const void *nb)
{
    if (!arr || !nb) return 0;
    for (uint32_t i = 0u; i < n; i++) {
        if (arr[i] == nb) return 1;
    }
    return 0;
}

/* Wave 17 W17-NM1: G2 commit implementation. Caller holds g_native_drv_lock.
 * `planes` is the per-CB plane usage table used for overwrite-aware desync recovery (a desynced plane may be
 * reused natively only when this capture uses it purely as a full-overwrite attachment with no live RADV
 * reference; the sticky latch is cleared only after the native clear/overwrite actually submitted).
 * When `chain`/`chain_plan`/`chain_blit` are non-NULL the render IB and the prepared native MEC blit IB are
 * submitted atomically as a mixed-CB chain with an internal ordering event. */
static int nvmtl_g2_commit_ex_locked(nvmtl_g2_runtime_capture *cap,
                                     void *wait_event, uint64_t wait_value, int wait_satisfied,
                                     void *signal_event, uint64_t signal_value,
                                     const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                     nvmtl_render_chain *chain, const nvmtl_blit_plan *chain_plan,
                                     const nvmtl_blit_submit_ctx *chain_blit,
                                     nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!cap) {
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_NULL_OR_MALFORMED);
        return -1;
    }
    if (!nvmtl_vk_native_render_g2_optin_process()) {
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_GATE_OFF);
        return -1;
    }
    if (!nvmtl_vk_native_ensure_open()) {
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
        return -1;
    }

    nvmtl_drv_done_ctx *done = nvmtl_drv_done_ctx_alloc();
    if (!done) {
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_NULL_OR_MALFORMED);
        return -1;
    }
    if (chain) {
        done->fn = nvmtl_chain_render_done;
        done->user = chain;
    } else {
        done->fn = on_complete;
        done->user = user;
    }

    nvmtl_render_io_ctx ioctx;
    memset(&ioctx, 0, sizeof ioctx);
    ioctx.tc = g_native_phxn;
    ioctx.done = done;

    /* Wave 14 W14-NM2: resolve cross-stage Metal events to the async runtime event slots. A missing slot or
     * unsupported event fails closed before any GPU work is submitted (done discards the retained signal). */
    if (wait_event && !wait_satisfied) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        nvmtl_drv_event_slot *ws = nvmtl_drv_event_slot_locked(wait_event, 1);
        if (ws) ioctx.wait_event = &ws->ev;
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!ioctx.wait_event) {
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);
            return -1;
        }
        ioctx.wait_value = wait_value;
    }
    if (signal_event) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        nvmtl_drv_event_slot *ss = nvmtl_drv_event_slot_locked(signal_event, 1);
        if (ss) ioctx.signal_event = &ss->ev;
        if (ss && signal_value > ss->promised) ss->promised = signal_value;
        pthread_mutex_unlock(&g_native_drv_events_lock);
        if (!ioctx.signal_event) {
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);
            return -1;
        }
        ioctx.signal_value = signal_value;
        done->signal_metal = (void *)CFRetain((CFTypeRef)signal_event);
        done->signal_value = signal_value;
    }

    /* Mandatory GFX11 SPI attribute ring BO (high window, 64 KiB aligned, 768 KiB on Phoenix). */
    uint32_t h = 0u;
    uint64_t va = 0ull, got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_ATTR_RING_DEFAULT_BYTES, NVMTL_G1_ATTR_RING_ALIGN,
                               0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_ATTR_RING_DEFAULT_BYTES || (va & (NVMTL_G1_ATTR_RING_ALIGN - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
        return -1;
    }
    const uint64_t attr_va = va;
    const uint32_t attr_bytes = (uint32_t)got;
    nvmtl_render_io_track_bo(&ioctx, h);

    /* Wave 7C / P10-3b: Set-0 T#/S# descriptor table BO (high window, 64B-aligned slots, CPU mapped). */
    h = 0u; va = 0ull; got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES, 256u, 0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_RUNTIME_SET0_SLOT_BYTES || (va & (NVMTL_G1_RUNTIME_SET0_SLOT_BYTES - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
        return -1;
    }
    void *g2_set0_cpu = nvmtl_phxn_c_bo_cpu_map(g_native_phxn, h);
    if (!g2_set0_cpu) {
        (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
        return -1;
    }
    const uint64_t g2_set0_va = va;
    const size_t g2_set0_cap = (size_t)(got < NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES ? got : NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES);
    nvmtl_render_io_track_bo(&ioctx, h);

    /* Wave 10 W10-NM1: optional aux staging BO for the VS vertex-input table + VBO V# table. */
    uint64_t g2_aux_va = 0ull;
    void *g2_aux_cpu = NULL;
    size_t g2_aux_cap = 0u;
    const size_t g2_aux_need = nvmtl_g2_runtime_capture_aux_bytes_needed(cap);
    if (g2_aux_need > 0u) {
        const size_t aux_bytes = (g2_aux_need + 4095u) & ~(size_t)4095u;
        h = 0u; va = 0ull; got = 0ull;
        if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, aux_bytes, 64u, 0u, 1, &h, &va, &got) ||
            got < g2_aux_need || (va & 63ull) != 0ull || (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
            if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
            nvmtl_render_io_free_bos(&ioctx);
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
            return -1;
        }
        g2_aux_cpu = nvmtl_phxn_c_bo_cpu_map(g_native_phxn, h);
        if (!g2_aux_cpu) {
            (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
            nvmtl_render_io_free_bos(&ioctx);
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_IO_OR_SUBMIT);
            return -1;
        }
        g2_aux_va = va;
        g2_aux_cap = (size_t)(got < aux_bytes ? got : aux_bytes);
        nvmtl_render_io_track_bo(&ioctx, h);
    }

    /* Acquire zero-copy native backing references (attachments, VBO/FBO, IBO) before submission.
     * Wave 18C M2 follow-up (Item 277): a shadow-diff native pass renders color0 into an isolated shadow
     * BO while RADV stays authoritative for the user's planes. It must not acquire/mark/release those
     * original G2 planes as natively written, nor refuse later shadow frames on a sticky desync caused
     * by the RADV reference itself (M2 g2_coh_desync_rejects=3). Normal (non-shadow-diff) commits still
     * enforce the sticky desync fail-closed gate.
     * Item 285: nvmtl_g2_runtime_capture_native_buf_count() is the filtered commit liveness view, so explicit
     * !"air.arg_unused" declared buffer slots and undeclared extra bound slots are never acquired here (no
     * Private mirror refresh/fence/native-read reference acquisition or commit blocking); live slots remain. */
    const int g2_shadow_diff = nvmtl_g2_runtime_capture_shadow_diff_active(cap);
    const uint32_t n_nb = g2_shadow_diff ? 0u : nvmtl_g2_runtime_capture_native_buf_count(cap);
    if (n_nb > NVMTL_NATIVE_ASYNC_MAX_BINDINGS) {
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_NULL_OR_MALFORMED);
        return -1;
    }
    void *pending_recover[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_pending_recover = 0u;
    for (uint32_t i = 0; i < n_nb; i++) {
        void *nb = NULL;
        if (nvmtl_g2_runtime_capture_native_buf_at(cap, i, &nb, NULL, NULL) != 0 || !nb) continue;
        int recovered = 0;
        const int allow_overwrite = nvmtl_g2_plane_overwrite_ok(planes, n_planes, nb);
        nvmtl_vk_native_buf_acquire_ex(nb, allow_overwrite, &recovered);
        done->native_bufs[done->n_native_bufs++] = nb;
        if (recovered && n_pending_recover < NVMTL_NATIVE_ASYNC_MAX_BINDINGS)
            pending_recover[n_pending_recover++] = nb;
    }
    /* Wave 16 W16-NM3 + Wave 17 W17-NM1: fail closed when any bound VMID-B plane is desynchronized from a
     * RADV boundary, EXCEPT a plane whose overwrite-aware recovery is pending for this capture (its native
     * clear/overwrite executes below and the latch clears only after submission). Zero GPU submission otherwise. */
    for (uint32_t i = 0; i < done->n_native_bufs; i++) {
        if (!nvmtl_vk_native_buf_is_coherent(done->native_bufs[i]) &&
            !nvmtl_vk_pending_has(pending_recover, n_pending_recover, done->native_bufs[i])) {
            const int allow_ow = nvmtl_g2_plane_overwrite_ok(planes, n_planes, done->native_bufs[i]);
            nvmtl_vk_g2_desync_reject_log("g2_commit", i, done->native_bufs[i], planes, n_planes, allow_ow);
            nvmtl_render_io_free_bos(&ioctx);
            nvmtl_g2_bridge_release_refs(done);
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_vk_native_coh_note_desync_reject();
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);
            return -1;
        }
    }

    /* Wave 8A / W8-N2: retain selector-23 IOSurface VMID-B leases pinned by the capture (e.g. a
     * linear IOSurface color0 target) across async GPU flight; the completion context releases them. */
    const uint32_t n_il = nvmtl_g2_runtime_capture_iosurface_lease_count(cap);
    if (n_il > NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES) {
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_g2_bridge_release_refs(done);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);
        return -1;
    }
    for (uint32_t i = 0; i < n_il; i++) {
        nvmtl_iosurface_vmidb_cache *ic = NULL;
        nvmtl_iosurface_vmidb_lease il;
        memset(&il, 0, sizeof il);
        if (nvmtl_g2_runtime_capture_iosurface_lease_at(cap, i, &ic, &il) != 0 || !ic || il.entry_id == 0ull)
            continue;
        if (nvmtl_iosurface_vmidb_retain(ic, &il) != NVMTL_IOSURF_VMIDB_OK) {
            nvmtl_render_io_free_bos(&ioctx);
            nvmtl_g2_bridge_release_refs(done);
            nvmtl_drv_done_ctx_discard(done);
            nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_UNSUPPORTED_STATE);
            return -1;
        }
        done->iosurf_caches[done->n_iosurf_leases] = ic;
        done->iosurf_leases[done->n_iosurf_leases] = il;
        done->n_iosurf_leases++;
    }

    if (chain && chain_plan && chain_blit) {
        ioctx.chain = chain;
        ioctx.chain_plan = chain_plan;
        ioctx.chain_blit = *chain_blit;
        ioctx.chain_blit_armed = 1;
    }

    nvmtl_g2_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = nvmtl_render_io_register_isa;
    io.alloc_scratch = nvmtl_render_io_alloc_scratch;
    io.submit_ib = nvmtl_render_io_submit_ib;
    io.fill_native = nvmtl_render_io_fill_native;
    io.native_buf_host = nvmtl_render_io_native_buf_host;
    io.ctx = &ioctx;
    io.attr_ring_va = attr_va;
    io.attr_ring_bytes = attr_bytes;
    io.set0_va = g2_set0_va;
    io.set0_cpu_buf = g2_set0_cpu;
    io.set0_cap = g2_set0_cap;
    io.aux_va = g2_aux_va;
    io.aux_cpu_buf = g2_aux_cpu;
    io.aux_cap = g2_aux_cap;
    io.fence_va = 0ull;
    io.fence_seq = 0ull;

    nvmtl_g2_runtime_submit_result res;
    const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &io, &res);
    if (ioctx.submitted) {
        /* Submission succeeded (or is in flight); done owns all render BOs, native references and leases.
         * Overwrite-aware desync recoveries are committed now that the native clear/overwrite executed. */
        for (uint32_t i = 0u; i < n_pending_recover; i++)
            nvmtl_vk_native_buf_g2_overwrite_commit(pending_recover[i]);
        return 0;
    }
    if (rc == 0) {
        /* Defensive: encode reported success without submitting. */
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_g2_bridge_release_refs(done);
        nvmtl_drv_done_ctx_discard(done);
        return -1;
    }
    /* Nothing was submitted: free render BOs, release native/lease references, recycle completion context. */
    if (nvmtl_g2_runtime_log_enabled())
        nvlog("native render G2: fallback err=%s", nvmtl_g2_runtime_last_error());
    nvmtl_render_io_free_bos(&ioctx);
    nvmtl_g2_bridge_release_refs(done);
    nvmtl_drv_done_ctx_discard(done);
    return -1;
}

int nvmtl_vk_native_render_g2_commit(nvmtl_g2_runtime_capture *cap, nvmtl_drv_complete_fn on_complete, void *user)
{
    return nvmtl_vk_native_render_g2_commit_ex(cap, NULL, 0ull, 0, NULL, 0ull, on_complete, user);
}

int nvmtl_vk_native_render_g2_commit_ex(nvmtl_g2_runtime_capture *cap,
                                        void *wait_event, uint64_t wait_value, int wait_satisfied,
                                        void *signal_event, uint64_t signal_value,
                                        nvmtl_drv_complete_fn on_complete, void *user)
{
    return nvmtl_vk_native_render_g2_commit_ex2(cap, wait_event, wait_value, wait_satisfied,
                                                signal_event, signal_value, NULL, 0u, on_complete, user);
}

int nvmtl_vk_native_render_g2_commit_ex2(nvmtl_g2_runtime_capture *cap,
                                         void *wait_event, uint64_t wait_value, int wait_satisfied,
                                         void *signal_event, uint64_t signal_value,
                                         const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                         nvmtl_drv_complete_fn on_complete, void *user)
{
    pthread_mutex_lock(&g_native_drv_lock);
    const int rc = nvmtl_g2_commit_ex_locked(cap, wait_event, wait_value, wait_satisfied,
                                             signal_event, signal_value, planes, n_planes,
                                             NULL, NULL, NULL, on_complete, user);
    pthread_mutex_unlock(&g_native_drv_lock);
    return rc;
}

/* ---- Wave 7C / P10-3b (Item 206): Multi-Pass Live Commit Bridge + Present Opt-In --------------------------- */

int nvmtl_vk_native_present_optin_process(void)
{
    if (!nvmtl_vk_native_render_optin_process()) return 0;
    return nvmtl_present_gate_init_from_env();
}

typedef struct {
    nvmtl_drv_done_ctx *done;
    int any;
    /* Wave 17 W17-NM1: overwrite-aware desync recovery for this multipass capture. */
    const nvmtl_g2_plane_usage_rec *planes;
    uint32_t n_planes;
    void *pending_recover[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_pending_recover;
} nvmtl_mp_bridge_res_ctx;

static void nvmtl_mp_bridge_release_resources(void *ctx, int gpu_ok)
{
    (void)gpu_ok;
    nvmtl_mp_bridge_res_ctx *rc = (nvmtl_mp_bridge_res_ctx *)ctx;
    if (!rc || !rc->done) return;
    nvmtl_drv_done_ctx *done = rc->done;
    for (uint32_t i = 0; i < done->n_iosurf_leases; i++) {
        if (done->iosurf_caches[i] && done->iosurf_leases[i].entry_id != 0ull)
            nvmtl_iosurface_vmidb_release(done->iosurf_caches[i], &done->iosurf_leases[i]);
    }
    done->n_iosurf_leases = 0u;
    for (uint32_t i = 0; i < done->n_native_bufs; i++)
        nvmtl_vk_native_buf_release(done->native_bufs[i], 0);
    done->n_native_bufs = 0u;
    rc->n_pending_recover = 0u; /* pending overwrite recoveries stay latched on encode failure */
    rc->any = 0;
}

static int nvmtl_mp_bridge_retain_resources(void *ctx, const nvmtl_mp_cb_capture *cb)
{
    nvmtl_mp_bridge_res_ctx *rc = (nvmtl_mp_bridge_res_ctx *)ctx;
    if (!rc || !rc->done || !cb) return -1;
    nvmtl_drv_done_ctx *done = rc->done;

    const uint32_t n_nb = nvmtl_mp_cb_capture_native_buf_count(cb);
    if (n_nb > NVMTL_NATIVE_ASYNC_MAX_BINDINGS) return -1;
    rc->n_pending_recover = 0u;
    for (uint32_t i = 0; i < n_nb; i++) {
        void *nb = NULL;
        if (nvmtl_mp_cb_capture_native_buf_at(cb, i, &nb, NULL, NULL) != 0 || !nb) continue;
        int recovered = 0;
        const int allow_overwrite = nvmtl_g2_plane_overwrite_ok(rc->planes, rc->n_planes, nb);
        nvmtl_vk_native_buf_acquire_ex(nb, allow_overwrite, &recovered);
        done->native_bufs[done->n_native_bufs++] = nb;
        if (recovered && rc->n_pending_recover < NVMTL_NATIVE_ASYNC_MAX_BINDINGS)
            rc->pending_recover[rc->n_pending_recover++] = nb;
    }
    /* Wave 16 W16-NM3 + Wave 17 W17-NM1: fail closed when any bound VMID-B plane is desynchronized from a
     * RADV boundary, except a pending overwrite-aware recovery committed after submission. */
    for (uint32_t i = 0; i < done->n_native_bufs; i++) {
        if (!nvmtl_vk_native_buf_is_coherent(done->native_bufs[i]) &&
            !nvmtl_vk_pending_has(rc->pending_recover, rc->n_pending_recover, done->native_bufs[i])) {
            const int allow_ow = nvmtl_g2_plane_overwrite_ok(rc->planes, rc->n_planes, done->native_bufs[i]);
            nvmtl_vk_g2_desync_reject_log("mp_commit", i, done->native_bufs[i], rc->planes, rc->n_planes, allow_ow);
            nvmtl_vk_native_coh_note_desync_reject();
            nvmtl_mp_bridge_release_resources(ctx, 0);
            return -1;
        }
    }

    const uint32_t n_il = nvmtl_mp_cb_capture_iosurface_lease_count(cb);
    if (n_il > NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES) {
        nvmtl_mp_bridge_release_resources(ctx, 0);
        return -1;
    }
    for (uint32_t i = 0; i < n_il; i++) {
        nvmtl_iosurface_vmidb_cache *ic = NULL;
        nvmtl_iosurface_vmidb_lease il;
        memset(&il, 0, sizeof il);
        if (nvmtl_mp_cb_capture_iosurface_lease_at(cb, i, &ic, &il) != 0 || !ic || il.entry_id == 0ull)
            continue;
        if (nvmtl_iosurface_vmidb_retain(ic, &il) != NVMTL_IOSURF_VMIDB_OK) {
            nvmtl_mp_bridge_release_resources(ctx, 0);
            return -1;
        }
        done->iosurf_caches[done->n_iosurf_leases] = ic;
        done->iosurf_leases[done->n_iosurf_leases] = il;
        done->n_iosurf_leases++;
    }
    rc->any = 1;
    return 0;
}

/* Wave 17 W17-NM1: multipass commit implementation. Caller holds g_native_drv_lock. */
static int nvmtl_mp_commit_locked(nvmtl_mp_cb_capture *cb,
                                  const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                  nvmtl_render_chain *chain, const nvmtl_blit_plan *chain_plan,
                                  const nvmtl_blit_submit_ctx *chain_blit,
                                  nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!cb) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_NULL_OR_MALFORMED);
        return -1;
    }
    if (!nvmtl_vk_native_render_optin_process() && !nvmtl_vk_native_render_g2_optin_process()) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_GATE_OFF);
        return -1;
    }
    if (!nvmtl_mp_bridge_enabled()) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_COMMIT_BRIDGE_OFF);
        return -1;
    }
    if (!nvmtl_vk_native_ensure_open()) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_IO_OR_SUBMIT);
        return -1;
    }
    nvmtl_drv_done_ctx *done = nvmtl_drv_done_ctx_alloc();
    if (!done) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_NULL_OR_MALFORMED);
        return -1;
    }
    if (chain) {
        done->fn = nvmtl_chain_render_done;
        done->user = chain;
    } else {
        done->fn = on_complete;
        done->user = user;
    }

    nvmtl_render_io_ctx ioctx;
    memset(&ioctx, 0, sizeof ioctx);
    ioctx.tc = g_native_phxn;
    ioctx.done = done;

    uint32_t h = 0u;
    uint64_t va = 0ull, got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_ATTR_RING_DEFAULT_BYTES, NVMTL_G1_ATTR_RING_ALIGN,
                               0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_ATTR_RING_DEFAULT_BYTES || (va & (NVMTL_G1_ATTR_RING_ALIGN - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_mp_note_refusal(NVMTL_MP_FB_IO_OR_SUBMIT);
        return -1;
    }
    const uint64_t attr_va = va;
    const uint32_t attr_bytes = (uint32_t)got;
    nvmtl_render_io_track_bo(&ioctx, h);

    h = 0u; va = 0ull; got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(g_native_phxn, NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES, 256u, 0u, 1, &h, &va, &got) ||
        got < NVMTL_G1_RUNTIME_SET0_SLOT_BYTES || (va & (NVMTL_G1_RUNTIME_SET0_SLOT_BYTES - 1u)) != 0ull ||
        (uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        if (h) (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_mp_note_refusal(NVMTL_MP_FB_IO_OR_SUBMIT);
        return -1;
    }
    void *set0_cpu = nvmtl_phxn_c_bo_cpu_map(g_native_phxn, h);
    if (!set0_cpu) {
        (void)nvmtl_phxn_c_bo_free(g_native_phxn, h);
        nvmtl_render_io_free_bos(&ioctx);
        nvmtl_drv_done_ctx_discard(done);
        nvmtl_mp_note_refusal(NVMTL_MP_FB_IO_OR_SUBMIT);
        return -1;
    }
    const uint64_t set0_va = va;
    const size_t set0_cap = (size_t)(got < NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES ? got : NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES);
    nvmtl_render_io_track_bo(&ioctx, h);

    if (chain && chain_plan && chain_blit) {
        ioctx.chain = chain;
        ioctx.chain_plan = chain_plan;
        ioctx.chain_blit = *chain_blit;
        ioctx.chain_blit_armed = 1;
    }

    nvmtl_mp_bridge_res_ctx rctx;
    memset(&rctx, 0, sizeof rctx);
    rctx.done = done;
    rctx.planes = planes;
    rctx.n_planes = n_planes;

    nvmtl_mp_bridge_io bio;
    memset(&bio, 0, sizeof bio);
    bio.retain_resources = nvmtl_mp_bridge_retain_resources;
    bio.release_resources = nvmtl_mp_bridge_release_resources;
    bio.ctx = &rctx;
    bio.io.register_isa = nvmtl_render_io_register_isa;
    bio.io.alloc_scratch = nvmtl_render_io_alloc_scratch;
    bio.io.submit_ib = nvmtl_render_io_submit_ib;
    bio.io.fill_native = nvmtl_render_io_fill_native;
    bio.io.ctx = &ioctx;
    bio.io.attr_ring_va = attr_va;
    bio.io.attr_ring_bytes = attr_bytes;
    bio.io.set0_va = set0_va;
    bio.io.set0_cpu_buf = set0_cpu;
    bio.io.set0_cap = set0_cap;
    bio.io.fence_va = 0ull;
    bio.io.fence_seq = 0ull;

    nvmtl_mp_submit_result res;
    (void)nvmtl_mp_bridge_commit(cb, &bio, &res);
    if (ioctx.submitted) {
        /* Submission in flight: done owns render BOs, native references, and IOSurface leases. Commit any
         * overwrite-aware desync recoveries now that the native clear/overwrite executed. */
        for (uint32_t i = 0u; i < rctx.n_pending_recover; i++)
            nvmtl_vk_native_buf_g2_overwrite_commit(rctx.pending_recover[i]);
        return 0;
    }
    /* Failure: bridge already released retained resources on encode failure; clean any remainder. */
    nvmtl_mp_bridge_release_resources(&rctx, 0);
    nvmtl_render_io_free_bos(&ioctx);
    nvmtl_drv_done_ctx_discard(done);
    return -1;
}

int nvmtl_vk_native_render_multipass_commit(nvmtl_mp_cb_capture *cb, nvmtl_drv_complete_fn on_complete, void *user)
{
    return nvmtl_vk_native_render_multipass_commit_ex(cb, NULL, 0u, on_complete, user);
}

int nvmtl_vk_native_render_multipass_commit_ex(nvmtl_mp_cb_capture *cb,
                                               const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                               nvmtl_drv_complete_fn on_complete, void *user)
{
    pthread_mutex_lock(&g_native_drv_lock);
    const int rc = nvmtl_mp_commit_locked(cb, planes, n_planes, NULL, NULL, NULL, on_complete, user);
    pthread_mutex_unlock(&g_native_drv_lock);
    return rc;
}

/* ---- Wave 17 W17-NM1: fail-closed Render G2 -> native MEC blit whole-CB chain commit ------------------------ */

/* Every blit buffer that is NOT already a render-capture native plane must be coherent before we submit.
 * Render-owned planes are ordered by the internal chain event and validated by the render segment's own
 * coherency gate (which may recover a desynced full-overwrite plane before the blit reads it). */
static int nvmtl_vk_chain_blit_bufs_coherent(const nvmtl_drv_blit_rec *rec,
                                             const nvmtl_g2_runtime_capture *cap,
                                             const nvmtl_mp_cb_capture *mp)
{
    if (!rec) return 0;
    for (uint32_t i = 0u; i < rec->n_bufs && i < NVMTL_DRV_BLIT_MAX_BUFS; i++) {
        void *nb = rec->bufs[i].native_buf;
        if (!nb) continue;
        int in_render = 0;
        if (cap) {
            const uint32_t n = nvmtl_g2_runtime_capture_native_buf_count(cap);
            for (uint32_t k = 0u; k < n && !in_render; k++) {
                void *rnb = NULL;
                if (nvmtl_g2_runtime_capture_native_buf_at(cap, k, &rnb, NULL, NULL) == 0 && rnb == nb)
                    in_render = 1;
            }
        } else if (mp) {
            const uint32_t n = nvmtl_mp_cb_capture_native_buf_count(mp);
            for (uint32_t k = 0u; k < n && !in_render; k++) {
                void *rnb = NULL;
                if (nvmtl_mp_cb_capture_native_buf_at(mp, k, &rnb, NULL, NULL) == 0 && rnb == nb)
                    in_render = 1;
            }
        }
        if (in_render) continue;
        if (!nvmtl_vk_native_buf_is_coherent(nb)) return 0;
    }
    return 1;
}

/* Shared chain prologue: validate/encode the blit segment, check non-render blit buffers, take the driver lock,
 * allocate the internal ordering chain and prepare (acquire) the blit resources. On failure releases everything
 * and counts one blit fallback reason. Returns 0 with g_native_drv_lock HELD on success. */
static int nvmtl_vk_blit_chain_prepare_locked(const nvmtl_drv_blit_rec *blit_rec,
                                              const nvmtl_g2_runtime_capture *cap,
                                              const nvmtl_mp_cb_capture *mp,
                                              nvmtl_drv_complete_fn on_complete, void *user,
                                              nvmtl_blit_plan *plan, nvmtl_render_chain **out_chain,
                                              nvmtl_blit_submit_ctx *out_bsc)
{
    nvmtl_blit_fallback_reason why = nvmtl_vk_native_blit_build_plan(blit_rec, plan);
    if (why != NVMTL_BLIT_FB_NONE) {
        nvmtl_vk_blit_fallback_log_rec("chain_plan", why, blit_rec);
        nvmtl_vk_native_blit_count_fallback(why);
        return -1;
    }
    if (!nvmtl_vk_chain_blit_bufs_coherent(blit_rec, cap, mp)) {
        nvmtl_vk_native_blit_plan_free(plan);
        nvmtl_vk_blit_fallback_log_rec("chain_vmid_gate", NVMTL_BLIT_FB_VMID_GATE, blit_rec);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_VMID_GATE);
        return -1;
    }
    pthread_mutex_lock(&g_native_drv_lock);
    if (!nvmtl_vk_native_blit_optin_process()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_vk_native_blit_plan_free(plan);
        nvmtl_vk_blit_fallback_log_rec("chain_disabled", NVMTL_BLIT_FB_DISABLED, blit_rec);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_DISABLED);
        return -1;
    }
    if (!nvmtl_vk_native_ensure_open()) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_vk_native_blit_plan_free(plan);
        nvmtl_vk_blit_fallback_log_rec("chain_open", NVMTL_BLIT_FB_NOT_INITIALISED, blit_rec);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_NOT_INITIALISED);
        return -1;
    }
    nvmtl_render_chain *ch = nvmtl_render_chain_new(on_complete, user);
    if (!ch) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_vk_native_blit_plan_free(plan);
        nvmtl_vk_blit_fallback_log_rec("chain_alloc", NVMTL_BLIT_FB_NOT_INITIALISED, blit_rec);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_NOT_INITIALISED);
        return -1;
    }
    why = nvmtl_vk_native_blit_prepare_submit_locked(blit_rec, nvmtl_chain_final_done, ch, 0, out_bsc);
    if (why != NVMTL_BLIT_FB_NONE) {
        pthread_mutex_unlock(&g_native_drv_lock);
        nvmtl_render_chain_destroy(ch);
        nvmtl_vk_native_blit_plan_free(plan);
        nvmtl_vk_blit_fallback_log_rec("chain_prepare", why, blit_rec);
        nvmtl_vk_native_blit_count_fallback(why);
        return -1;
    }
    *out_chain = ch;
    return 0;
}

static void nvmtl_vk_blit_chain_cleanup_failure_locked(nvmtl_blit_plan *plan, nvmtl_render_chain *ch,
                                                       nvmtl_blit_submit_ctx *bsc)
{
    if (bsc && bsc->ctx) nvmtl_vk_native_blit_release_ctx(bsc->ctx);
    if (ch) nvmtl_render_chain_destroy(ch);
    pthread_mutex_unlock(&g_native_drv_lock);
    nvmtl_vk_native_blit_plan_free(plan);
    nvmtl_vk_blit_fallback_log("chain_render_fail", NVMTL_BLIT_FB_INELIGIBLE_OP, NULL, -1, -1);
    nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_INELIGIBLE_OP);
}

static void nvmtl_vk_blit_chain_cleanup_success(nvmtl_blit_plan *plan, nvmtl_blit_submit_ctx *bsc)
{
    if (bsc && bsc->sig_slot && bsc->signal_value > bsc->sig_slot->promised) {
        pthread_mutex_lock(&g_native_drv_events_lock);
        if (bsc->signal_value > bsc->sig_slot->promised) bsc->sig_slot->promised = bsc->signal_value;
        pthread_mutex_unlock(&g_native_drv_events_lock);
    }
    pthread_mutex_unlock(&g_native_drv_lock);
    nvmtl_vk_native_blit_note_stats(plan);
    nvmtl_vk_native_blit_plan_free(plan);
}

int nvmtl_vk_native_render_g2_blit_chain_commit(nvmtl_g2_runtime_capture *cap,
                                                void *wait_event, uint64_t wait_value, int wait_satisfied,
                                                void *signal_event, uint64_t signal_value,
                                                const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                                nvmtl_drv_blit_rec *blit_rec,
                                                nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!cap || !blit_rec) {
        nvmtl_vk_blit_fallback_log("chain_null", NVMTL_BLIT_FB_INELIGIBLE_OP, blit_rec, -1, -1);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_INELIGIBLE_OP);
        return -1;
    }
    nvmtl_blit_plan plan;
    nvmtl_render_chain *ch = NULL;
    nvmtl_blit_submit_ctx bsc;
    memset(&bsc, 0, sizeof bsc);
    if (nvmtl_vk_blit_chain_prepare_locked(blit_rec, cap, NULL, on_complete, user, &plan, &ch, &bsc) != 0)
        return -1;
    /* Both segments' resources are now acquired and the blit IB is validated. Encode the render segment and
     * enqueue both IBs atomically (render IP_GFX first, blit IP_COMPUTE deferred on the internal chain event). */
    const int rc = nvmtl_g2_commit_ex_locked(cap, wait_event, wait_value, wait_satisfied,
                                             signal_event, signal_value, planes, n_planes,
                                             ch, &plan, &bsc, NULL, NULL);
    if (rc != 0) {
        nvmtl_vk_blit_chain_cleanup_failure_locked(&plan, ch, &bsc);
        return -1;
    }
    nvmtl_vk_blit_chain_cleanup_success(&plan, &bsc);
    return 0;
}

int nvmtl_vk_native_render_multipass_blit_chain_commit(nvmtl_mp_cb_capture *cb,
                                                       const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                                       nvmtl_drv_blit_rec *blit_rec,
                                                       nvmtl_drv_complete_fn on_complete, void *user)
{
    if (!cb || !blit_rec) {
        nvmtl_vk_blit_fallback_log("chain_null", NVMTL_BLIT_FB_INELIGIBLE_OP, blit_rec, -1, -1);
        nvmtl_vk_native_blit_count_fallback(NVMTL_BLIT_FB_INELIGIBLE_OP);
        return -1;
    }
    nvmtl_blit_plan plan;
    nvmtl_render_chain *ch = NULL;
    nvmtl_blit_submit_ctx bsc;
    memset(&bsc, 0, sizeof bsc);
    if (nvmtl_vk_blit_chain_prepare_locked(blit_rec, NULL, cb, on_complete, user, &plan, &ch, &bsc) != 0)
        return -1;
    const int rc = nvmtl_mp_commit_locked(cb, planes, n_planes, ch, &plan, &bsc, NULL, NULL);
    if (rc != 0) {
        nvmtl_vk_blit_chain_cleanup_failure_locked(&plan, ch, &bsc);
        return -1;
    }
    nvmtl_vk_blit_chain_cleanup_success(&plan, &bsc);
    return 0;
}

/* ---- Wave 7A / P10-3a (Item 198): IOSurface VMID-B Import Cache & Live G1/G2 Shadow-Diff Bridge ------------- */

static void nvmtl_vk_iosurface_ensure_cache_locked(void)
{
    if (g_native_iosurf_vmidb_cache || g_native_iosurf_init_attempted) return;
    if (!nvmtl_vk_native_ensure_open() || !g_native_phxn) return;
    g_native_iosurf_init_attempted = 1;

    const uint64_t conn = nvmtl_phxn_c_connection(g_native_phxn);
    if (conn == 0ull) return;

    struct nvmtl_phx_transport *tr = NULL;
    const int st = nvmtl_phx_iosurface_transport_open_borrowed(conn, 0ull, 1, &tr);
    if (st != 0 || !tr) {
        nvlog("native iosurface vmidb: borrowed selector-23 transport init failed (%d); failing closed", st);
        return;
    }
    nvmtl_iosurface_vmidb_ops iops;
    memset(&iops, 0, sizeof iops);
    if (nvmtl_phx_iosurface_transport_bind_ops(tr, &iops.bo_import_iosurface, &iops.bo_free, &iops.ctx) != 0) {
        nvmtl_phx_iosurface_transport_close(tr);
        return;
    }

    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&iops, NVMTL_IOSURF_VMIDB_DEFAULT_CAPACITY);
    if (!cache) {
        nvmtl_phx_iosurface_transport_close(tr);
        return;
    }
    g_native_iosurf_phx_tr = tr;
    g_native_iosurf_vmidb_cache = cache;
    nvmtl_g1_runtime_set_iosurface_vmidb_cache(cache);
    nvmtl_g2_runtime_set_iosurface_vmidb_cache(cache);
    nvlog("native iosurface vmidb: selector-23 import cache armed (cap=%u)", NVMTL_IOSURF_VMIDB_DEFAULT_CAPACITY);
}

int nvmtl_vk_native_iosurface_prepare_import(uint32_t surface_id, uint32_t plane)
{
    if (surface_id == 0u || plane != 0u) return -1;
    if (!nvmtl_vk_native_render_optin_process() && !nvmtl_vk_native_render_g2_optin_process()) return -1;

    uint64_t cookie = 0ull;
    if (nvmtl_surf_share_cookie(surface_id, &cookie) != 0 || cookie == 0ull) return -1;

    pthread_mutex_lock(&g_native_drv_lock);
    nvmtl_vk_iosurface_ensure_cache_locked();
    int rc = -1;
    if (g_native_iosurf_phx_tr && g_native_iosurf_vmidb_cache) {
        if (nvmtl_phx_iosurface_transport_register_cookie(g_native_iosurf_phx_tr, surface_id, plane, cookie) == 0) {
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_native_drv_lock);
    return rc;
}

void nvmtl_vk_native_iosurface_invalidate(uint32_t surface_id, uint32_t plane)
{
    if (surface_id == 0u) return;
    nvmtl_iosurface_vmidb_cache *cache = nvmtl_g1_runtime_get_iosurface_vmidb_cache();
    if (!cache) return;
    (void)nvmtl_iosurface_vmidb_invalidate_surface(cache, surface_id, plane);
    pthread_mutex_lock(&g_native_drv_lock);
    if (g_native_iosurf_phx_tr && plane == 0u) {
        (void)nvmtl_phx_iosurface_transport_unregister_cookie(g_native_iosurf_phx_tr, surface_id, 0u);
    }
    pthread_mutex_unlock(&g_native_drv_lock);
}

static void nvmtl_vk_shadow_diff_nvlog_sink(const char *line, void *user)
{
    (void)user;
    if (!line || !line[0]) return;
    /* Structured shadow-diff summaries always pass nvmtl_log_failure() (see nvmtl_log_failure.h), so a passing
     * scene is still visible in release syslog. Also mirror the bounded line to stderr so a live probe that
     * captures the driver process output sees the literal `shadow-diff[g2]: status=exact N/N` line. */
    nvlog("%s", line);
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
}

static void nvmtl_vk_shadow_diff_ensure_sink(void)
{
    static int armed = 0;
    if (!__atomic_exchange_n(&armed, 1, __ATOMIC_ACQ_REL)) {
        nvmtl_g1_shadow_diff_set_log_sink(nvmtl_vk_shadow_diff_nvlog_sink, NULL);
    }
}

struct nvmtl_vk_shadow_diff_session {
    pthread_mutex_t              lock;
    pthread_cond_t               cond;
    int                          done;
    nvmtl_pm4_status             status;
    nvmtl_g1_shadow_diff_backend backend;
    uint32_t                     width;
    uint32_t                     height;
    uint32_t                     row_pitch;
    size_t                       buf_bytes;
    nvmtl_g1_shadow_diff_fmt     format;
    uint32_t                     shadow_bo_handle;
    void                        *shadow_cpu;
    uint64_t                     shadow_gpu_va;
};

static void nvmtl_vk_shadow_diff_done_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    nvmtl_vk_shadow_diff_session *s = (nvmtl_vk_shadow_diff_session *)user;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->status = status;
    s->done = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static nvmtl_vk_shadow_diff_session *nvmtl_vk_shadow_diff_session_alloc(nvmtl_g1_shadow_diff_backend backend,
                                                                        uint32_t width,
                                                                        uint32_t height,
                                                                        uint32_t row_pitch,
                                                                        size_t buf_bytes,
                                                                        nvmtl_g1_shadow_diff_fmt fmt,
                                                                        const void *initial_ref_pixels,
                                                                        size_t initial_ref_bytes)
{
    if (width == 0u || height == 0u || row_pitch == 0u || buf_bytes == 0u) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    nvmtl_vk_shadow_diff_ensure_sink();

    nvmtl_phxn_c *tc = NULL;
    pthread_mutex_lock(&g_native_drv_lock);
    if (nvmtl_vk_native_ensure_open()) tc = g_native_phxn;
    pthread_mutex_unlock(&g_native_drv_lock);
    if (!tc) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }

    uint32_t bo_h = 0u;
    uint64_t bo_va = 0ull, bo_got = 0ull;
    if (!nvmtl_phxn_c_bo_alloc(tc, (uint64_t)buf_bytes, 4096u, 0u, 0, &bo_h, &bo_va, &bo_got) ||
        bo_h == 0u || bo_va == 0ull || bo_got < (uint64_t)buf_bytes) {
        if (bo_h) (void)nvmtl_phxn_c_bo_free(tc, bo_h);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }
    void *cpu = nvmtl_phxn_c_bo_cpu_map(tc, bo_h);
    if (!cpu) {
        (void)nvmtl_phxn_c_bo_free(tc, bo_h);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }
    if (initial_ref_pixels && initial_ref_bytes >= buf_bytes) {
        memcpy(cpu, initial_ref_pixels, buf_bytes);
    } else {
        memset(cpu, 0, buf_bytes);
    }

    nvmtl_vk_shadow_diff_session *s = (nvmtl_vk_shadow_diff_session *)calloc(1u, sizeof *s);
    if (!s) {
        (void)nvmtl_phxn_c_bo_free(tc, bo_h);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }
    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        free(s);
        (void)nvmtl_phxn_c_bo_free(tc, bo_h);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }
    if (pthread_cond_init(&s->cond, NULL) != 0) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        (void)nvmtl_phxn_c_bo_free(tc, bo_h);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_ALLOC_FAILED);
        return NULL;
    }
    s->backend = backend;
    s->width = width;
    s->height = height;
    s->row_pitch = row_pitch;
    s->buf_bytes = buf_bytes;
    s->format = fmt;
    s->shadow_bo_handle = bo_h;
    s->shadow_cpu = cpu;
    s->shadow_gpu_va = bo_va;
    return s;
}

static void nvmtl_vk_shadow_diff_session_free(nvmtl_vk_shadow_diff_session *s)
{
    if (!s) return;
    nvmtl_phxn_c *tc = g_native_phxn;
    if (tc && s->shadow_bo_handle) {
        (void)nvmtl_phxn_c_bo_free(tc, s->shadow_bo_handle);
        s->shadow_bo_handle = 0u;
    }
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_g1_shadow_diff_start(nvmtl_g1_runtime_capture *cap,
                                                                         const void *initial_ref_pixels,
                                                                         size_t initial_ref_bytes)
{
    if (!nvmtl_g1_shadow_diff_enabled() || !cap) return NULL;
    uint32_t w = 0u, h = 0u, pitch = 0u;
    uint64_t alloc = 0ull, orig_va = 0ull;
    nvmtl_g1_pixel_format gfmt = NVMTL_G1_FMT_INVALID;
    nvmtl_g1_load_action load_act = NVMTL_G1_LOAD_DONT_CARE;
    if (nvmtl_g1_runtime_capture_color0_info(cap, &w, &h, &pitch, &alloc, &gfmt, &load_act, &orig_va) != 0 ||
        w == 0u || h == 0u || pitch == 0u || alloc == 0ull || orig_va == 0ull) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    nvmtl_g1_shadow_diff_fmt dfmt = NVMTL_G1_DIFF_FMT_BGRA8;
    if (nvmtl_g1_shadow_diff_fmt_from_g1((uint32_t)gfmt, &dfmt) != 0) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT);
        return NULL;
    }
    const size_t need = (size_t)alloc;
    const void *seed = (load_act == NVMTL_G1_LOAD_LOAD) ? initial_ref_pixels : NULL;
    nvmtl_vk_shadow_diff_session *s =
        nvmtl_vk_shadow_diff_session_alloc(NVMTL_G1_DIFF_BACKEND_G1, w, h, pitch, need, dfmt, seed, initial_ref_bytes);
    if (!s) return NULL;

    if (nvmtl_g1_runtime_capture_override_color0_va(cap, s->shadow_gpu_va, (uint64_t)s->buf_bytes) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    if (nvmtl_vk_native_render_commit(cap, nvmtl_vk_shadow_diff_done_cb, s) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL);
        return NULL;
    }
    return s;
}

nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_g2_shadow_diff_start(nvmtl_g2_runtime_capture *cap,
                                                                         const void *initial_ref_pixels,
                                                                         size_t initial_ref_bytes)
{
    if (!nvmtl_g1_shadow_diff_enabled() || !cap) return NULL;
    uint32_t w = 0u, h = 0u, pitch = 0u, mtl_fmt = 0u, load_act = 0u;
    uint64_t orig_va = 0ull;
    if (nvmtl_g2_runtime_capture_color0_info(cap, &w, &h, &pitch, &mtl_fmt, &load_act, &orig_va, NULL) != 0 ||
        w == 0u || h == 0u || pitch == 0u || orig_va == 0ull) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    nvmtl_g1_shadow_diff_fmt dfmt = NVMTL_G1_DIFF_FMT_BGRA8;
    if (nvmtl_g1_shadow_diff_fmt_from_mtl(mtl_fmt, &dfmt) != 0) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT);
        return NULL;
    }
    /* Wave 14C fix #1: the shadow BO must cover the full native color0 span and the target must be
     * a 1x non-resolve surface. MSAA / resolve targets are refused before any BO allocation or
     * native submission (a 16 KiB shadow BO for a 4x MSAA target left sample planes unmapped). */
    uint64_t span = 0ull;
    if (nvmtl_g2_runtime_capture_color0_shadow_span(cap, &span) != 0 || span > (uint64_t)SIZE_MAX) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    const void *seed = (load_act == NVMTL_G2_MTL_LOAD_LOAD) ? initial_ref_pixels : NULL;
    nvmtl_vk_shadow_diff_session *s = nvmtl_vk_shadow_diff_session_alloc(
        NVMTL_G1_DIFF_BACKEND_G2, w, h, pitch, (size_t)span, dfmt, seed, initial_ref_bytes);
    if (!s) return NULL;

    if (nvmtl_g2_runtime_capture_override_color0_va(cap, s->shadow_gpu_va, (uint64_t)s->buf_bytes) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    if (nvmtl_vk_native_render_g2_commit(cap, nvmtl_vk_shadow_diff_done_cb, s) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL);
        return NULL;
    }
    return s;
}

/* Wave 18C (Item 273): record a shadow-diff skip AND publish the static skip-reason string to the
 * multipass TLS so the NVMTL_RENDER_G2_LOG=1 nvmtl-g2: mp-refuse line never prints an empty reason=.
 * mp_mask stays 0x0 and multipass fallback histograms are untouched (non-encode skip). */
static void nvmtl_vk_mp_shadow_diff_skip(nvmtl_g1_shadow_diff_skip_reason reason)
{
    nvmtl_g1_shadow_diff_record_skip(reason);
    nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)reason));
}

nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_multipass_shadow_diff_start(nvmtl_mp_cb_capture *cb,
                                                                                const void *initial_ref_pixels,
                                                                                size_t initial_ref_bytes)
{
    if (!nvmtl_g1_shadow_diff_enabled()) {
        nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_DISABLED));
        return NULL;
    }
    if (!cb) {
        nvmtl_mp_note_skip_reason("shadow-diff multipass capture missing");
        return NULL;
    }
    /* Wave 15 W15-NM1: exact shadow-diff semantics for same-CB multi-pass captures.
     *
     * Shadow-diff runs the native sequence against an isolated shadow BO and pixel-compares it with
     * the RADV-authoritative result. For a single render pass the final color0 is the only native
     * write surface, so redirecting it to the shadow BO leaves the RADV target untouched.
     *
     * For a same-CB multi-pass sequence (>= 2 passes) the intermediate passes write their RTTs and
     * depths directly into native VMID-B buffers that RADV also owns; native execution would race
     * with the RADV recording and corrupt the producer->consumer intermediate pixels. Shadow-diff
     * therefore fails the whole CB closed to RADV (zero native submission, zero shadow BO allocation)
     * and records a structured skip reason. Multi-pass RTT correctness is validated by the offline
     * VA/T# parity + inter-pass barrier audit and by exact probe pixel checks, not shadow-diff. */
    if (nvmtl_mp_cb_capture_pass_count(cb) != 1u) {
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED);
        return NULL;
    }
    int is_g2 = 0;
    uint32_t w = 0u, h = 0u, pitch = 0u, fmt_raw = 0u, load_act = 0u;
    uint64_t orig_va = 0ull;
    if (nvmtl_mp_cb_capture_last_color0_info(cb, &is_g2, &w, &h, &pitch, &fmt_raw, &load_act, &orig_va) != 0 ||
        w == 0u || h == 0u || pitch == 0u || orig_va == 0ull) {
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    nvmtl_g1_shadow_diff_fmt dfmt = NVMTL_G1_DIFF_FMT_BGRA8;
    const int fres = nvmtl_g1_shadow_diff_fmt_from_mtl(fmt_raw, &dfmt);
    if (fres != 0) {
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT);
        return NULL;
    }
    const uint64_t span = (uint64_t)pitch * (uint64_t)h;
    if (span == 0ull || span > (uint64_t)SIZE_MAX) {
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    const void *seed = (load_act == NVMTL_G2_MTL_LOAD_LOAD) ? initial_ref_pixels : NULL;
    nvmtl_vk_shadow_diff_session *s = nvmtl_vk_shadow_diff_session_alloc(
        NVMTL_G1_DIFF_BACKEND_G2, w, h, pitch, (size_t)span, dfmt, seed, initial_ref_bytes);
    if (!s) {
        nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_ALLOC_FAILED));
        return NULL;
    }
    if (nvmtl_mp_cb_capture_override_last_color0_va(cb, s->shadow_gpu_va, (uint64_t)s->buf_bytes) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM);
        return NULL;
    }
    if (nvmtl_vk_native_render_multipass_commit(cb, nvmtl_vk_shadow_diff_done_cb, s) != 0) {
        nvmtl_vk_shadow_diff_session_free(s);
        nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL);
        return NULL;
    }
    return s;
}

typedef struct {
    nvmtl_vk_shadow_diff_session *sess;
    const uint8_t                *ref_pixels;
    uint32_t                      ref_row_pitch;
    size_t                        ref_buf_bytes;
    nvmtl_g1_shadow_diff_fmt      ref_format;
} nvmtl_vk_shadow_diff_finish_ctx;

static int nvmtl_vk_shadow_diff_wait_cb(void *ctx)
{
    nvmtl_vk_shadow_diff_finish_ctx *fc = (nvmtl_vk_shadow_diff_finish_ctx *)ctx;
    nvmtl_vk_shadow_diff_session *s = fc ? fc->sess : NULL;
    if (!s) return -1;
    pthread_mutex_lock(&s->lock);
    while (!s->done) pthread_cond_wait(&s->cond, &s->lock);
    const nvmtl_pm4_status st = s->status;
    pthread_mutex_unlock(&s->lock);
    return (st == NVMTL_PM4_OK) ? 0 : -1;
}

static int nvmtl_vk_shadow_diff_readback_cb(void *ctx, nvmtl_g1_shadow_diff_live_input *io)
{
    nvmtl_vk_shadow_diff_finish_ctx *fc = (nvmtl_vk_shadow_diff_finish_ctx *)ctx;
    if (!fc || !fc->sess || !io || !fc->ref_pixels || !fc->sess->shadow_cpu) return -1;
    nvmtl_vk_shadow_diff_session *s = fc->sess;
    io->width = s->width;
    io->height = s->height;
    io->row_pitch = s->row_pitch;
    io->buf_bytes = s->buf_bytes;
    io->format = s->format;
    io->native_pixels = (const uint8_t *)s->shadow_cpu;
    io->ref_pixels = fc->ref_pixels;
    io->ref_row_pitch = fc->ref_row_pitch ? fc->ref_row_pitch : s->row_pitch;
    io->ref_buf_bytes = fc->ref_buf_bytes ? fc->ref_buf_bytes : s->buf_bytes;
    io->ref_format = fc->ref_format;
    return 0;
}

static void nvmtl_vk_shadow_diff_cleanup_cb(void *ctx)
{
    nvmtl_vk_shadow_diff_finish_ctx *fc = (nvmtl_vk_shadow_diff_finish_ctx *)ctx;
    if (!fc || !fc->sess) return;
    nvmtl_vk_shadow_diff_session_free(fc->sess);
    fc->sess = NULL;
}

int nvmtl_vk_shadow_diff_session_finish(nvmtl_vk_shadow_diff_session *sess,
                                        const uint8_t *ref_pixels,
                                        uint32_t ref_row_pitch,
                                        size_t ref_buf_bytes,
                                        uint32_t ref_mtl_format)
{
    if (!sess) return 0;
    nvmtl_g1_shadow_diff_fmt rfmt = sess->format;
    if (ref_mtl_format != 0u) {
        if (nvmtl_g1_shadow_diff_fmt_from_mtl(ref_mtl_format, &rfmt) != 0) {
            nvmtl_vk_shadow_diff_session_discard(sess);
            nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT);
            return -1;
        }
    }
    nvmtl_vk_shadow_diff_finish_ctx fc;
    memset(&fc, 0, sizeof fc);
    fc.sess = sess;
    fc.ref_pixels = ref_pixels;
    fc.ref_row_pitch = ref_row_pitch;
    fc.ref_buf_bytes = ref_buf_bytes;
    fc.ref_format = rfmt;

    nvmtl_g1_shadow_diff_live_ops lops;
    lops.wait_native = nvmtl_vk_shadow_diff_wait_cb;
    lops.readback_pair = nvmtl_vk_shadow_diff_readback_cb;
    lops.cleanup = nvmtl_vk_shadow_diff_cleanup_cb;
    lops.ctx = &fc;

    nvmtl_g1_shadow_diff_result res;
    nvmtl_g1_shadow_diff_skip_reason skip = NVMTL_G1_DIFF_SKIP_NONE;
    return nvmtl_g1_shadow_diff_run_live(&lops, sess->backend, &res, &skip);
}

void nvmtl_vk_shadow_diff_session_discard(nvmtl_vk_shadow_diff_session *sess)
{
    if (!sess) return;
    pthread_mutex_lock(&sess->lock);
    while (!sess->done) pthread_cond_wait(&sess->cond, &sess->lock);
    pthread_mutex_unlock(&sess->lock);
    nvmtl_vk_shadow_diff_session_free(sess);
}
