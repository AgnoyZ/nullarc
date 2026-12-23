#!/usr/bin/env python3
"""Item 265 offline contract checks for the P0/P1/P2 wiring that cannot be linked into a host binary (the v2
user-client selectors and the kernel backend). Behavioural coverage of the scheduler/IP/BO-table pieces lives in
tests/core/test_softreset_liveness.cpp, test_gfx11_reset.cpp, test_bo_table_spill.cpp and test_softreset.cpp; this
file pins the glue and the hard invariants (kKextBuild=36, no EAGAIN, honest WAITSEQ, additive ABI flags, os_log
mirror justification, privacy).
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
errors = []


def check(cond, name):
    if not cond:
        errors.append(name)
        print("FAIL", name)


def text(rel):
    return (ROOT / rel).read_text()


def function(texto, signature):
    start = texto.index(signature)
    brace = texto.index("{", start) if not signature.endswith("{") else start + len(signature) - 1
    depth, end = 1, brace + 1
    while depth:
        depth += (texto[end] == "{") - (texto[end] == "}")
        end += 1
    return texto[start:end]


def main():
    tables = text("src/phxbringup/v2/PhxV2Tables.h")
    check("static constexpr uint32_t kKextBuild = 36;" in tables, "kKextBuild stays 36")
    check("kKextBuild = 37" not in tables and "kKextBuild = 35" not in tables, "no kKextBuild bump")

    # ---- honest WAITSEQ: lost generations never read as completion ---------------------------------------------
    client = text("src/phxbringup/v2/PhxNativeClient.cpp")
    wait = function(client, "IOReturn IOAccelPhxNativeClient::doWaitSeq(IOExternalMethodArguments *a) {")
    check("resultLockFree(tk)" in wait, "doWaitSeq consults resultLockFree with the ticket generation")
    check("owner_->sched().result(tk)" in wait, "doWaitSeq takes the exact cold result for a stale generation")
    check("kIOReturnAborted" in wait, "doWaitSeq answers kIOReturnAborted for a lost generation")
    check("owner_->sched().lostSeq(target)" in wait, "doWaitSeq checks the lost ranges for old tickets")
    check("deviceLostLatch()" in wait, "doWaitSeq fails closed once deviceLost is latched")
    check("phx::sched::Status::Faulted" in wait or "Status::Faulted" in wait, "doWaitSeq treats Faulted as lost")
    check("PHXN_SEQ_LAST" in wait and "PHXN_WAIT_CAP_NS" in wait, "doWaitSeq keeps the WAITSEQ ABI shape")
    # the aborted path returns before any noteWaitTimeout / success bookkeeping
    i_abort = wait.index("if (aborted) return kIOReturnAborted;")
    check(i_abort < wait.index("owner_->noteWaitTimeout"), "aborted wait does not record a wait-timeout fault")
    submit = function(client, "IOReturn IOAccelPhxNativeClient::doSubmit(IOExternalMethodArguments *a) {")
    check("deviceLostLatch()) return kIOReturnAborted" in submit, "doSubmit refuses new work once deviceLost latched")
    check("kClientVisTotal" in client and "vramOverflowToHiUma = true" in client, "shell budgets + UMA overflow fallback wired")
    check("table_.budgets()" in client, "QUERYINFO reports the table's real budgets")
    check("PHXN_INFO_DEVICE_LOST" in client, "QUERYINFO advertises the device-lost latch")
    check("kRecentTickets = 64" in text("src/phxbringup/v2/PhxNativeClient.h"), "ticket ring remembers the generation")

    abi = text("src/phxbringup/PhxNativeABI.h")
    check("#define PHXN_INFO_DEVICE_LOST  (1u << 3)" in abi, "additive PHXN_INFO_DEVICE_LOST bit")
    check("#define PHXN_INFO_HUNG         (1u << 0)" in abi, "existing flags untouched")

    # ---- scheduler contract ------------------------------------------------------------------------------------
    sched = text("src/phxbringup/core/sched/softreset.cpp")
    check("probeQueue(c)" in sched and "kProbeMagic" in sched, "post-reset liveness probe present")
    check("latchDeviceLostLocked(DeviceLostReason::ProbeTimeout)" in sched, "probe failure latches deviceLost")
    check("latchDeviceLostLocked(DeviceLostReason::ResetCallbackFailed)" in sched, "reset callback failure latches deviceLost")
    check("resetInProgress" in sched, "probe gates submits")
    wd = text("src/phxbringup/core/sched/watchdog.cpp")
    check("DeviceLostReason::ResetRetryCap" in wd and "resetRetryMax" in wd, "bounded reset retry cap in watchdog")
    check("if (__atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0) return;" in wd, "watchdog silent once deviceLost")
    sub = text("src/phxbringup/core/sched/submit.cpp")
    check("deviceLost" in sub and "resetInProgress" in sub, "submit refuses a lost device / waits out a probe")
    fault = text("src/phxbringup/core/sched/fault.cpp")
    for f in ("f.ibVa", "f.ibDw", "f.ctx", "f.grbmStatus", "f.cpStat", "f.vmFaultStatus", "f.vmFaultAddr"):
        check(f in fault, "fault snapshot captures " + f)
    reset = text("src/phxbringup/core/ip/gfx11_reset.cpp")
    for c in ("kMesApiResetOpcode", "kResetRegGrbmSoftReset", "kGrbmSoftResetCp", "kGrbmSoftResetGfx",
              "kResetRegRlcSafeMode", "kResetRegVmFaultStatus", "vm::tlbFlush", "kBootCsbGfx11"):
        check(c in reset, "gfx11 reset uses " + c)

    # ---- shell wiring ------------------------------------------------------------------------------------------
    svc = text("src/phxbringup/v2/PhxBringupService.cpp")
    check("ops.softReset = [](void *c, phx::sched::ResetPlan *plan)" in svc, "Ops::softReset returns the status + plan")
    check("schedSoftReset(plan)" in svc and "ip::gfx11LastReset(&o)" in svc, "shell fills the plan from the GFX11 outcome")
    check("p.bootIo = &d->bootHw_;" in svc, "GFX11 reset IO seam bound at init")
    check("registerHangTelemetrySysctls();" in svc, "hang telemetry table registered")
    check('"phxf r=%u' in svc and '"phxr ib=0x%llx' in svc, "first-fault lines logged")
    check("device lost latched: reason=" in svc, "deviceLost latch logged")
    check("registerHangTelemetrySysctls" in text("src/phxbringup/v2/PhxBringupService.h"), "telemetry declared")

    # ---- XNU sysctl contract: never EAGAIN ---------------------------------------------------------------------
    changed = ["src/phxbringup/core/backend_iokit.cpp", "src/phxbringup/core/ip/gfx11_reset.cpp",
               "src/phxbringup/core/sched/softreset.cpp", "src/phxbringup/core/sched/watchdog.cpp",
               "src/phxbringup/core/sched/submit.cpp", "src/phxbringup/core/mm/bo_table.cpp",
               "src/phxbringup/v2/PhxNativeClient.cpp", "src/phxbringup/v2/PhxBringupService.cpp"]
    for rel in changed:
        code = "\n".join(line.split("//")[0] for line in text(rel).splitlines())
        check("EAGAIN" not in code, "no EAGAIN in " + rel)

    # ---- unified log mirror + K2 justification ----------------------------------------------------------------
    backend = text("src/phxbringup/core/backend_iokit.cpp")
    check("#include <os/log.h>" in backend, "os/log.h included in the kext backend")
    check("os_log_error(OS_LOG_DEFAULT" in backend and 'os_log(OS_LOG_DEFAULT, "phx[I] %{public}s", buf)' in backend,
          "phx_os_log mirrors to os_log")
    carch = text("tools/check_core_arch.py")
    check('"_os_log_internal"' in carch and '"_os_log_default"' in carch, "os_log imports justified in K2_JUSTIFIED")

    # ---- NVMTL: device-lost fail-closed + attribution ---------------------------------------------------------
    res = text("src/nmplugin/nvmtl_ctx_resilience.h")
    check("nvmtl_ctx_resilience_on_device_lost" in res, "device-lost policy present")
    check("nvmtl_ctx_resilience_on_verified_reset" in res, "verified-reset policy present")
    check("device_lost_latched" in res and "verified_reset_recoveries" in res, "resilience state fields")
    vk = text("src/nmplugin/nvmtl_vk.c")
    check("nvmtl_vk_handle_device_lost_locked(NVMTL_REFUSE_DEVICE_LOST)" in vk, "VK_ERROR_DEVICE_LOST latches for all roles")
    check("nvmtl_vk_log_cb_attrib(" in vk and "nvmtl_vk_cmd_note_surface" in vk, "first-failure attribution wired")
    check("diag_pipe_hash" in text("src/nmplugin/nvmtl_vk.h"), "cmd buffer attribution block")
    objs = text("src/nmplugin/NVMTLObjects.m")
    check(objs.count("nvmtl_vk_cmd_note_surface(&_cb->_c") >= 3, "bound surfaces recorded at texture bind sites")
    refusal = text("src/nmplugin/nvmtl_cmd_refusal.h")
    check("NVMTL_REFUSE_DEVICE_LOST" in refusal and '"DEVICE_LOST"' in refusal, "additive refusal code")
    dev = text("src/nmplugin/NVMTLDevice.m")
    check("__atomic_store_n(&r->_iGen, r->_iGen + 1, __ATOMIC_RELEASE)" in dev, "image generation release-published")
    check("__atomic_store_n(&t->_viewGen, gen, __ATOMIC_RELEASE)" in dev, "view generation release-published")
    check("_rapidUpgrades" in dev and "rapid=%u" in dev, "upgrade churn telemetry")

    # ---- spill fix: shell budgets are the #17 values -----------------------------------------------------------
    wb = text("src/phxbringup/core/mm/wired_budget.h")
    check("kVisTotal  = 1024ull << 20" in wb, "wired_budget defines the #17 visible pool")
    for name, val in (("kClientVisTotal", "1024ull << 20"), ("kClientHiTotal", "3072ull << 20"),
                      ("kClientGttCap", "2048ull << 20"), ("kClientGttMaxBo", "512ull << 20")):
        check(re.search(r"%s\s*=\s*%s;" % (name, re.escape(val)), tables) is not None, f"{name} == #17 value")

    # ---- legacy v1 file untouched + privacy (no personal paths in the changed files) ---------------------------
    import hashlib
    pinned = (ROOT / "src/phxbringup/PhxBringup.cpp").read_bytes()
    check(hashlib.sha256(pinned).hexdigest() ==
          "81f45aa2e8166bc6ebed4106129bebebfd70f9b4bbea6dbe389be46263e3c699",
          "legacy src/phxbringup/PhxBringup.cpp untouched (pinned SHA-256)")
    for rel in changed + ["docs/gfx11-hang-recovery-and-attribution.md"]:
        t = text(rel)
        check("/Users/" not in t and "/home/" not in t, "no personal absolute path in " + rel)

    if errors:
        print("test_item265_hang_recovery_contract: FAILED (%d)" % len(errors))
        return 1
    print("test_item265_hang_recovery_contract: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
