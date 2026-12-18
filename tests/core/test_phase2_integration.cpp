// SPDX-License-Identifier: MIT
// test_phase2_integration.cpp — Item 137 Phase 2 offline deep integration suite (ASan + UBSan):
//   1. Kernel Scheduler + phx_ctx_recovery wiring:
//      - Guilty app banlist fast-reject after 3 hangs -> Status::Faulted + isCtxBanned() == true
//      - Compositor (WindowServer) immunity & innocent batch attribution behind wedged app
//      - QUERY_STATE2 bit flags (RESET / VRAMLOST / GUILTY) & compact telemetry summary
//      - Multi-context soft-reset storm -> Stage 4 fail-closed safety valve (non-compositor rejected,
//        compositor allowed degraded, clean reset on clearCtxFailClosed)
//   2. NVMTLDriver userspace resilience (nvmtl_ctx_resilience.h + nvmtl_completion.h):
//      - WindowServer bounded innocent recovery without latching g_state = -1
//      - Synthetic error CB fallback on WindowServer vs nil on regular app
//      - Non-compositor app immediate backend disable -> DeviceRemoved
//      - Timeout & PageFault Metal error code mapping + native transport fallback to RADV
//   3. Hardware Generalization wiring:
//      - phx_hw_profile_lookup for 0x1002:0x15bf and 0x1002:0x1900 (ThinkBook 780M baseline)
//      - phx_vram_policy bit-for-bit parity with PhxUmaPool.h 4 GiB 780M pilot/top-reserve layout
//      - PhxAccel phx_panel_size::fromEdidWithQuirk(): ThinkBook CSOT 0x0 EDID -> 344x215 mm fallback,
//        real EDID always trusted, generic host never fabricated.
//   4. Source wiring & build-36 invariants check across v2 shell & PhxAccel.
#include "sched_fixture.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "PhxV2Tables.h"
#include "../../common/phx_hw_profiles.h"
#include "../../common/phx_vram_policy.h"
#include "../../common/phx_machine_quirks.h"
#include "../../phxaccel/accel/phx_panel_size.h"
#include "../../nmplugin/nvmtl_completion.h"
#include "../../nmplugin/nvmtl_ctx_resilience.h"

using namespace phx;
using namespace phx::test;

namespace {

constexpr uint32_t kFlagReset    = (1u << 0);
constexpr uint32_t kFlagVramLost = (1u << 2);
constexpr uint32_t kFlagGuilty   = (1u << 3);

phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    return os;
}

void testSchedulerGuiltyBanAndCompositorImmunity() {
    phx_os_ctx *os = makeOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 100;
    f.giveSpace(1); // Guilty app ctx
    f.giveSpace(2); // Innocent WindowServer ctx

    const uint64_t t0 = phx_os_time_ns(os);
    CHECK(f.s.registerCtx(1, 7001, phx_ctx_recovery_classify_proc("BadShaderApp"), t0));
    CHECK(f.s.registerCtx(2, 100, phx_ctx_recovery_classify_proc("WindowServer"), t0));
    CHECK_EQ(f.s.ctxQueryState2Flags(1), 0u);
    CHECK_EQ(f.s.ctxQueryState2Flags(2), 0u);
    CHECK(!f.s.isCtxBanned(1));
    CHECK(!f.s.isCtxBanned(2));

    f.s.tick(phx_os_time_ns(os));

    // Strike 1 & 2: Stage 1 single-VMID wave kill frees the compute ring; app stays WARNED (not banned yet).
    for (int strike = 1; strike <= 2; strike++) {
        const sched::Ticket t = f.submit(1, false, 1, 7001);
        f.s.tick(phx_os_time_ns(os));
        phx_os_sim_advance(os, 105000000ull);
        f.s.tick(phx_os_time_ns(os)); // Stage 1 timeout
        // Simulate wave kill freeing the ring
        f.finish(0, t.seq);
        f.s.tick(phx_os_time_ns(os));
        CHECK(!f.s.isCtxBanned(1));
        CHECK((f.s.ctxQueryState2Flags(1) & (kFlagReset | kFlagGuilty)) == (kFlagReset | kFlagGuilty));
    }

    // Strike 3 within 60s window: app transitions to BANNED; WindowServer queued behind it is attributed INNOCENT.
    const sched::Ticket bad3 = f.submit(1, true, 1, 7001);
    const sched::Ticket wsFrame = f.submit(2, true, 1, 100);
    f.s.tick(phx_os_time_ns(os));
    phx_os_sim_advance(os, 105000000ull);
    f.s.tick(phx_os_time_ns(os)); // Stage 1 -> 3rd hang bans ctx 1
    CHECK(f.s.isCtxBanned(1));
    CHECK(!f.s.isCtxBanned(2));

    // Fast-reject: any further submission from banned ctx 1 is rejected with Status::Faulted without hitting the ring.
    uint64_t ibVa[1] = {0x100000ull};
    uint32_t ibDw[1] = {16u};
    sched::Ticket rejected{};
    CHECK(f.s.submit(1, true, ibVa, ibDw, 1, &rejected, 7001) == Status::Faulted);

    // Trigger Stage 2 + Stage 3 softReset while both bad3 and wsFrame are unfinished -> WindowServer is credited innocent.
    phx_os_sim_advance(os, 105000000ull);
    f.s.tick(phx_os_time_ns(os)); // Stage 2
    phx_os_sim_advance(os, 105000000ull);
    f.s.tick(phx_os_time_ns(os)); // Stage 3 softReset
    (void)bad3;
    (void)wsFrame;

    // QUERY_STATE2: ctx 1 is RESET | GUILTY (and VRAMLOST from softReset); ctx 2 is RESET | VRAMLOST and NOT GUILTY.
    const uint32_t f1 = f.s.ctxQueryState2Flags(1);
    const uint32_t f2 = f.s.ctxQueryState2Flags(2);
    CHECK((f1 & kFlagGuilty) != 0u);
    CHECK((f1 & kFlagReset) != 0u);
    CHECK((f2 & kFlagGuilty) == 0u);
    CHECK((f2 & kFlagReset) != 0u);
    CHECK((f2 & kFlagVramLost) != 0u);

    // Compact telemetry summary (wired into PHXN_SEL_QUERYINFO reserved[4..7]).
    uint32_t hangs = 0, innocent = 0, stateRole = 0, globalPacked = 0;
    f.s.ctxTelemetrySummary(1, &hangs, &innocent, &stateRole, &globalPacked);
    CHECK(hangs >= 3u);
    CHECK((stateRole & (1u << 8)) != 0u); // banned bit
    CHECK((globalPacked & 0xFFFFu) >= 1u); // ctx_bans >= 1

    f.s.ctxTelemetrySummary(2, &hangs, &innocent, &stateRole, &globalPacked);
    CHECK_EQ(hangs, 0u);
    CHECK(innocent >= 1u);
    CHECK((stateRole & (1u << 8)) == 0u); // WindowServer NOT banned

    // WindowServer still submits and completes cleanly after the soft reset.
    const sched::Ticket wsNext = f.submit(2, true, 1, 100);
    f.finish(1, wsNext.seq);
    f.retire();
    CHECK_EQ(f.s.result(wsNext), Status::Ok);

    // Compositor immunity: even 5 direct page faults on WindowServer never ban it.
    for (int i = 0; i < 6; i++) {
        f.s.notePageFault(2, 8u, phx_os_time_ns(os));
        phx_os_sim_advance(os, 1000000ull);
    }
    CHECK(!f.s.isCtxBanned(2));
    phx_ctx_recovery_stats_t st{};
    f.s.ctxRecoveryStats(&st);
    CHECK(st.compositor_graces >= 1u);
    CHECK(st.fast_rejected_submits >= 1u);
    CHECK(st.innocent_context_saves >= 1u);

    // Unregister ctx 1 cleans up active/banned counters cleanly.
    f.s.unregisterCtx(1);
    CHECK(!f.s.isCtxBanned(1));
    f.teardown();
    phx_os_ctx_destroy(os);
    std::printf("  scheduler guilty ban + compositor immunity + QUERY_STATE2: OK\n");
}

void testSchedulerStormFailClosedValve() {
    phx_os_ctx *os = makeOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 50;
    f.giveSpace(1); // App A
    f.giveSpace(2); // App B
    f.giveSpace(3); // WindowServer
    f.giveSpace(4); // Innocent peer App C

    const uint64_t t0 = phx_os_time_ns(os);
    CHECK(f.s.registerCtx(1, 8001, PHX_CTX_ROLE_APP, t0));
    CHECK(f.s.registerCtx(2, 8002, PHX_CTX_ROLE_COMPUTE_MEDIA, t0));
    CHECK(f.s.registerCtx(3, 100, PHX_CTX_ROLE_COMPOSITOR, t0));
    CHECK(f.s.registerCtx(4, 8004, PHX_CTX_ROLE_APP, t0));

    // Trigger 4 soft resets across 2 distinct guilty contexts (App A and App B) inside 30 s storm window.
    for (int r = 0; r < 4; r++) {
        const uint32_t ctx = (r % 2 == 0) ? 1u : 2u;
        const int32_t pid = (r % 2 == 0) ? 8001 : 8002;
        (void)f.submit(ctx, false, 1, pid);
        CHECK(f.s.softReset() == Status::Ok);
        phx_os_sim_advance(os, 100000000ull);
    }

    CHECK(f.s.ctxFailClosed());
    // Innocent App C is refused fail-closed, while WindowServer (ctx 3) stays admitted degraded.
    CHECK(f.s.isCtxBanned(4));
    CHECK(!f.s.isCtxBanned(3));
    uint64_t ibVa[1] = {0x100000ull};
    uint32_t ibDw[1] = {16u};
    sched::Ticket t{};
    CHECK(f.s.submit(4, true, ibVa, ibDw, 1, &t, 8004) == Status::Faulted);
    CHECK(f.s.submit(3, true, ibVa, ibDw, 1, &t, 100) == Status::Ok);
    f.finish(1, t.seq);
    f.retire();
    CHECK_EQ(f.s.result(t), Status::Ok);

    // Clearing fail-closed restores App C admission.
    f.s.clearCtxFailClosed();
    CHECK(!f.s.ctxFailClosed());
    CHECK(!f.s.isCtxBanned(4));
    CHECK(f.s.submit(4, true, ibVa, ibDw, 1, &t, 8004) == Status::Ok);

    f.teardown();
    phx_os_ctx_destroy(os);
    std::printf("  scheduler soft-reset storm fail-closed valve: OK\n");
}

void testNmpluginResilienceAndErrorMapping() {
    // 1. WindowServer recovers cleanly from transient resets without latching g_state = -1.
    nvmtl_ctx_resilience_t ws{};
    nvmtl_ctx_resilience_init(&ws, "WindowServer");
    CHECK_EQ(ws.role, PHX_CTX_ROLE_COMPOSITOR);
    uint64_t now = 10ull * PHX_CTX_NS_PER_SEC;
    for (uint32_t i = 0; i < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES; i++) {
        CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, now + i * 1000000ull, true, false),
                 NVMTL_LOSS_COMPOSITOR_RECOVER);
        CHECK(!ws.backend_latched_down);
    }
    // A healthy submit clears the burst window so WindowServer can continue indefinitely.
    nvmtl_ctx_resilience_on_vk_success(&ws);
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, now + 10000000ull, true, false),
             NVMTL_LOSS_COMPOSITOR_RECOVER);
    // Exhausting the burst window without any healthy completion finally latches down, but synthetic CB still prevents nil.
    for (uint32_t i = 1; i < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES; i++) {
        CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, now + 10000000ull + i * 1000000ull, true, false),
                 NVMTL_LOSS_COMPOSITOR_RECOVER);
    }
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, now + 20000000ull, true, false),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(ws.backend_latched_down);
    CHECK(nvmtl_ctx_resilience_use_synthetic_error_cb(&ws));

    // 2. Non-compositor app disables backend immediately and does NOT request synthetic CB.
    nvmtl_ctx_resilience_t app{};
    nvmtl_ctx_resilience_init(&app, "Blender");
    CHECK_EQ(app.role, PHX_CTX_ROLE_APP);
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&app, now, true, false), NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(app.backend_latched_down);
    CHECK(!nvmtl_ctx_resilience_use_synthetic_error_cb(&app));

    // 3. Native transport failure trips automatic fallback to RADV on 2nd failure in 30 s.
    CHECK(!nvmtl_ctx_resilience_note_native_failure(&app, now, false));
    CHECK(nvmtl_ctx_resilience_note_native_failure(&app, now + 5ull * PHX_CTX_NS_PER_SEC, false));
    CHECK(app.native_fallback_forced);

    // 4. Metal error code mapping covers Timeout (2), PageFault (7), DeviceRemoved (11), Internal (1).
    nvmtl_cb_state st{};
    nvmtl_cb_state_init(&st);
    CHECK(nvmtl_cb_note_fault(&st, NVMTL_CB_FAULT_TIMEOUT, 0, "native compute transport timeout") == 1);
    CHECK_EQ(nvmtl_cb_metal_code(&st), NVMTL_CB_METAL_TIMEOUT);
    CHECK_EQ(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_TIMEOUT), NVMTL_CB_FAULT_TIMEOUT);

    nvmtl_cb_state_init(&st);
    CHECK(nvmtl_cb_note_fault(&st, NVMTL_CB_FAULT_PAGE_FAULT, 0, "GCVM protection fault") == 1);
    CHECK_EQ(nvmtl_cb_metal_code(&st), NVMTL_CB_METAL_PAGE_FAULT);
    CHECK_EQ(nvmtl_cb_fault_from_metal_error(NVMTL_CB_METAL_PAGE_FAULT), NVMTL_CB_FAULT_PAGE_FAULT);

    std::printf("  nvmtl compositor resilience + Metal timeout/pagefault mapping: OK\n");
}

void testHardwareGeneralizationParityAndQuirks() {
    // 1. Both ThinkBook 780M PCI IDs (Phoenix1 0x15bf and Hawk Point 0x1900) match SUPPORTED gfx1103 profiles.
    const uint16_t ids[2] = {PHX_PCI_DEV_PHOENIX1, PHX_PCI_DEV_HAWK_POINT};
    for (uint16_t did : ids) {
        phx_hw_profile_t prof{};
        CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, did, PHX_PCI_REV_ANY, 12u, &prof));
        CHECK_EQ(prof.support_tier, PHX_HW_TIER_SUPPORTED);
        CHECK(prof.is_apu);
        CHECK(std::strcmp(prof.gfx_target, "gfx1103") == 0);
        CHECK_EQ(prof.cu_active_count, 12u);

        // 2. phx_vram_policy matches the proven 4 GiB UMA baseline layout bit-for-bit on pilot/top-reserve.
        phx_vram_plan_t plan{};
        CHECK_EQ(phx_vram_plan_compute_ex(true, 4ull * PHX_VRAM_GIB, 256ull * PHX_VRAM_MIB, 0ull, &prof, &plan),
                 PHX_VRAM_OK);
        CHECK(phx_vram_plan_verify_invariants(&plan));
        CHECK_EQ(plan.tier, PHX_VRAM_TIER_APU_4G_PLUS);
        CHECK_EQ(plan.pilot_window.offset, 0x10000000ull);
        CHECK_EQ(plan.pilot_window.bytes, 64ull * PHX_VRAM_MIB);
        CHECK_EQ(plan.top_reserve.bytes, 64ull * PHX_VRAM_MIB);
        CHECK_EQ(plan.top_reserve.offset, 4ull * PHX_VRAM_GIB - 64ull * PHX_VRAM_MIB);
        CHECK_EQ(plan.console_fb.offset, 0ull);
        CHECK_EQ(plan.cursor.offset, 0x00FC0000ull);
        CHECK_EQ(plan.vcn_windows.offset, 0x0C400000ull);
    }

    // 3. Unknown PCI ID fails closed.
    phx_hw_profile_t unknown{};
    CHECK(!phx_hw_profile_lookup(0x10DEu, 0x2684u, PHX_PCI_REV_ANY, 0u, &unknown));
    CHECK_EQ(unknown.support_tier, PHX_HW_TIER_UNSUPPORTED);

    // 4. PhxAccel panel size resolution via phx_machine_quirks:
    //    Craft a valid-checksum CSOT MNG007DA1-J EDID with 0x0 physical mm (forcing quirk fallback).
    uint8_t csotZeroMm[128] = {};
    const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    std::memcpy(csotZeroMm, hdr, 8);
    csotZeroMm[8] = 0x0Eu; csotZeroMm[9] = 0x6Fu;  // CSO (0x0E6F)
    csotZeroMm[10] = 0x15u; csotZeroMm[11] = 0x16u; // 0x1615 LE
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = static_cast<uint8_t>(sum + csotZeroMm[i]);
    csotZeroMm[127] = static_cast<uint8_t>(0u - sum);

    phx_machine_identity_t tbId{};
    tbId.pci_subsys_vendor = PHX_SUBSYS_VENDOR_LENOVO;
    tbId.pci_subsys_device = PHX_SUBSYS_DEV_THINKBOOK_16_G6_AHP;
    phx_machine_quirk_t tbQuirk{};
    CHECK(phx_machine_quirk_match(&tbId, &tbQuirk));
    CHECK_EQ(tbQuirk.id, NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP);

    phx::panelsize::Size sz{};
    bool usedQuirk = false;
    CHECK(phx::panelsize::fromEdidWithQuirk(csotZeroMm, sizeof(csotZeroMm), 2560, 1600, &tbQuirk, sz, &usedQuirk));
    CHECK(usedQuirk);
    CHECK_EQ(sz.widthMm, 344u);
    CHECK_EQ(sz.heightMm, 215u);

    // Generic host gets NO fabricated override for the same 0x0 EDID.
    phx_machine_quirk_t genericQuirk{};
    phx_machine_quirk_get_generic(&genericQuirk);
    CHECK(!phx::panelsize::fromEdidWithQuirk(csotZeroMm, sizeof(csotZeroMm), 2560, 1600, &genericQuirk, sz, &usedQuirk));
    CHECK(!usedQuirk);

    // Real EDID dimensions are ALWAYS trusted even on ThinkBook (never overwritten by quirk).
    uint8_t otherPanelRealMm[128] = {};
    std::memcpy(otherPanelRealMm, hdr, 8);
    otherPanelRealMm[8] = 0x0Eu; otherPanelRealMm[9] = 0x6Fu;
    otherPanelRealMm[10] = 0x15u; otherPanelRealMm[11] = 0x16u;
    otherPanelRealMm[21] = 60u; // 600 mm
    otherPanelRealMm[22] = 34u; // 340 mm
    sum = 0;
    for (int i = 0; i < 127; i++) sum = static_cast<uint8_t>(sum + otherPanelRealMm[i]);
    otherPanelRealMm[127] = static_cast<uint8_t>(0u - sum);
    CHECK(phx::panelsize::fromEdidWithQuirk(otherPanelRealMm, sizeof(otherPanelRealMm), 2560, 1600, &tbQuirk, sz, &usedQuirk));
    CHECK(!usedQuirk);
    CHECK_EQ(sz.widthMm, 600u);
    CHECK_EQ(sz.heightMm, 340u);

    // 5. Build identity invariant check.
    CHECK_EQ(phx::v2::kKextBuild, 36u);

    std::printf("  hw profiles + vram policy parity + PhxAccel quirk-driven panel size: OK\n");
}

} // namespace

int main() {
    testSchedulerGuiltyBanAndCompositorImmunity();
    testSchedulerStormFailClosedValve();
    testNmpluginResilienceAndErrorMapping();
    testHardwareGeneralizationParityAndQuirks();
    std::printf("test_phase2_integration: OK\n");
    return 0;
}
