/* Unified Native Metal runtime, included once by either production or legacy umbrella. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include "nvmtl_vk.h"
#include "nvmtl_native_driver.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_multipass.h"
#include "nvmtl_native_present_iosurface.h"
#include "nvmtl_native_iosurface_vmidb.h"
#include "nvmtl_ctx_resilience.h"
static void nvmtl_native_get_compute_limits(uint32_t max_count[3], uint32_t max_size[3], uint32_t *max_inv);
static int nvmtl_vk_native_compile_var(nvk_pipeline *p, const uint32_t tg[3]);
static nvmtl_native_var *nvmtl_vk_native_find_var(nvk_pipeline *p, const uint32_t tg[3]);

static pthread_mutex_t g_resil_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_ctx_resilience_t g_resil;
static void nvmtl_resil_ensure_locked(void)
{
    if (!g_resil.initialized) nvmtl_ctx_resilience_init(&g_resil, getprogname());
}
int nvmtl_vk_native_fallback_forced(void)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    int forced = g_resil.native_fallback_forced ? 1 : 0;
    pthread_mutex_unlock(&g_resil_lock);
    return forced;
}
int nvmtl_vk_note_native_transport_failure(void)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    int forced = nvmtl_ctx_resilience_note_native_failure(&g_resil, now_ns, false) ? 1 : 0;
    pthread_mutex_unlock(&g_resil_lock);
    return forced;
}
void nvmtl_vk_native_resilience_stats(uint64_t *transport_failures, int *fallback_forced)
{
    pthread_mutex_lock(&g_resil_lock);
    nvmtl_resil_ensure_locked();
    if (transport_failures) *transport_failures = (uint64_t)g_resil.native_transport_fails;
    if (fallback_forced) *fallback_forced = g_resil.native_fallback_forced ? 1 : 0;
    pthread_mutex_unlock(&g_resil_lock);
}
static nvmtl_compute_backend_stats g_compute_backend_stats;

void nvmtl_pipeline_native_free(nvk_pipeline *p)
{
    if (!p) return;
    free(p->native_spv); p->native_spv = NULL; p->native_spv_len = 0;
    free(p->native_air_ll); p->native_air_ll = NULL;
    free(p->native_air_fc_specs); p->native_air_fc_specs = NULL; p->native_air_fc_count = 0;
    for (uint32_t i = 0; i < p->n_native_air_var && i < NVMTL_NATIVE_MAX_AIR_VAR; i++) {
        if (p->native_air_var[i].compiled) {
            nvmtl_air_nir_compiled_free((nvmtl_air_nir_compiled *)p->native_air_var[i].compiled);
            free(p->native_air_var[i].compiled);
        }
        memset(&p->native_air_var[i], 0, sizeof p->native_air_var[i]);
    }
    p->n_native_air_var = 0; p->native_air_compiled = NULL;
    memset(p->native_air_tg, 0, sizeof p->native_air_tg); p->native_air_attempted = 0;
    for (uint32_t i = 0; i < p->n_native_var && i < NVMTL_NATIVE_MAX_VAR; i++) {
        free(p->native_var[i].isa); memset(&p->native_var[i], 0, sizeof p->native_var[i]);
    }
    p->n_native_var = 0;
}

static uint16_t g_vendor, g_pci_device;
static uint32_t g_device_id;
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
    if (d) CFRelease(d); IOObjectRelease(pci); return v;
}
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
    pthread_mutex_unlock(&g_accelerator_lock); return accepted;
}
uint16_t nvmtl_vk_vendor(void)
{
    pthread_mutex_lock(&g_accelerator_lock); uint16_t selected = g_vendor; pthread_mutex_unlock(&g_accelerator_lock);
    if (selected) return selected;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    uint16_t v = s ? nvmtl_vk_set_accelerator(s) : 0; if (s) IOObjectRelease(s); if (v) return v;
    s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    v = s ? nvmtl_vk_set_accelerator(s) : 0; if (s) IOObjectRelease(s); return v;
}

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
    uint32_t max_count[3] = {0}, max_size[3] = {0}, max_inv = 0;
    nvmtl_native_get_compute_limits(max_count, max_size, &max_inv);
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
        if (max_count[d] && grid[d] > max_count[d]) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
        if (max_size[d] && tg[d] > max_size[d]) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return -1;
        }
    }
    if (max_inv &&
        (uint64_t)tg[0] * tg[1] * tg[2] > max_inv) {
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
    uint32_t max_count[3] = {0}, max_size[3] = {0}, max_inv = 0;
    nvmtl_native_get_compute_limits(max_count, max_size, &max_inv);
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
            (max_size[d] && tg[d] > max_size[d])) {
            nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
            return -1;
        }
        invocations *= (uint64_t)tg[d];
    }
    if (invocations > (uint64_t)NVMTL_GFX11_MAX_TG_INVOCATIONS ||
        (max_inv && invocations > max_inv)) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    /* Non-zero 4-byte-aligned GPU VA, 4-byte-aligned offset, offset + 12 <= buffer size, no overflow. */
    if (nvmtl_pm4_validate_indirect(native_va, native_size, offset, tg) != NVMTL_PM4_OK) {
        nvmtl_vk_native_rec_note_ineligible(rec, NVMTL_NATIVE_FALLBACK_INDIRECT);
        return -1;
    }
    /* The grid is GPU-only, so the driver cannot fill translator's grid-derived push constants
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
 * It owns the VMID B BO and the nvmtl_buf_coh state machine. The RADV fallback buffer stays alive and is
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
 * fallback image (via the existing upload path) and the VMID-B plane (host copy), so A and B are coherent again.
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
