// SPDX-License-Identifier: MIT
// test_lock_order.cpp — the sim's lock-contract enforcement (G1/G3 support): the DAG
// Client(1) -> Gpu(2) -> Uma(3), Gpu(2) -> Telemetry(3), Smu / Rlc leaves, the "no blocking call under a mutex"
// rule, and the delay_us cap. With strict_lock_order the sim aborts on a violation, so this test turns strict
// off and asserts every violation IS recorded with the right kind and ranks, and that the legal orders are not.
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>

#include "harness.h"

using namespace phx;
using namespace phx::test;

static void legalOrderIsSilent(phx_os_ctx *os) {
    phx_os_mutex *client = phx_os_mutex_alloc(os, "client", PHX_OS_RANK_CLIENT);
    phx_os_mutex *gpu    = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
    phx_os_mutex *uma    = phx_os_mutex_alloc(os, "uma", PHX_OS_RANK_UMA);
    phx_os_mutex *tel    = phx_os_mutex_alloc(os, "tel", PHX_OS_RANK_TELEMETRY);
    phx_os_mutex *smu    = phx_os_mutex_alloc(os, "smu", PHX_OS_RANK_SMU);
    phx_os_mutex *rlc    = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    CHECK(client && gpu && uma && tel && smu && rlc);
    phx_os_sim_reset_violation(os);
    // Client -> Gpu -> Uma
    phx_os_mutex_lock(client); phx_os_mutex_lock(gpu); phx_os_mutex_lock(uma);
    phx_os_mutex_unlock(uma); phx_os_mutex_unlock(gpu); phx_os_mutex_unlock(client);
    // Gpu -> Telemetry
    phx_os_mutex_lock(gpu); phx_os_mutex_lock(tel); phx_os_mutex_unlock(tel); phx_os_mutex_unlock(gpu);
    // Client -> Uma directly (skipping Gpu is allowed: ranks still increase)
    phx_os_mutex_lock(client); phx_os_mutex_lock(uma); phx_os_mutex_unlock(uma); phx_os_mutex_unlock(client);
    // the leaves alone
    phx_os_mutex_lock(smu); phx_os_mutex_unlock(smu);
    phx_os_mutex_lock(rlc); phx_os_mutex_unlock(rlc);
    // delay under a lock is allowed up to the cap
    phx_os_mutex_lock(gpu); phx_os_delay_us(os, PHX_OS_MAX_DELAY_UNDER_LOCK_US); phx_os_mutex_unlock(gpu);
    CHECK(phx_os_sim_last_violation(os) == nullptr);
    phx_os_mutex_free(client); phx_os_mutex_free(gpu); phx_os_mutex_free(uma);
    phx_os_mutex_free(tel); phx_os_mutex_free(smu); phx_os_mutex_free(rlc);
}

static void inversionsAreRecorded(phx_os_ctx *os) {
    phx_os_mutex *client = phx_os_mutex_alloc(os, "client", PHX_OS_RANK_CLIENT);
    phx_os_mutex *gpu    = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
    phx_os_mutex *uma    = phx_os_mutex_alloc(os, "uma", PHX_OS_RANK_UMA);
    phx_os_mutex *tel    = phx_os_mutex_alloc(os, "tel", PHX_OS_RANK_TELEMETRY);
    phx_os_mutex *smu    = phx_os_mutex_alloc(os, "smu", PHX_OS_RANK_SMU);
    phx_os_mutex *rlc    = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    // Uma -> Gpu (rank 3 then 2): inversion
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(uma); phx_os_mutex_lock(gpu);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 1); CHECK_EQ(v->outer_rank, 3); CHECK_EQ(v->inner_rank, 2); }
    phx_os_mutex_unlock(gpu); phx_os_mutex_unlock(uma);
    // Gpu -> Client: inversion
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(gpu); phx_os_mutex_lock(client);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 1); CHECK_EQ(v->outer_rank, 2); CHECK_EQ(v->inner_rank, 1); }
    phx_os_mutex_unlock(client); phx_os_mutex_unlock(gpu);
    // Telemetry -> Gpu: inversion
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(tel); phx_os_mutex_lock(gpu);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 1); }
    phx_os_mutex_unlock(gpu); phx_os_mutex_unlock(tel);
    // a leaf held together with anything, or with the other leaf: violation
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(gpu); phx_os_mutex_lock(smu);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 1); }
    phx_os_mutex_unlock(smu); phx_os_mutex_unlock(gpu);
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(smu); phx_os_mutex_lock(rlc);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 1); CHECK_EQ(v->outer_rank, 8); CHECK_EQ(v->inner_rank, 9); }
    phx_os_mutex_unlock(rlc); phx_os_mutex_unlock(smu);
    phx_os_mutex_free(client); phx_os_mutex_free(gpu); phx_os_mutex_free(uma);
    phx_os_mutex_free(tel); phx_os_mutex_free(smu); phx_os_mutex_free(rlc);
}

static void blockingUnderLockIsRecorded(phx_os_ctx *os) {
    phx_os_mutex *gpu = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
    phx_os_mem *m = nullptr;
    // mem_alloc under a lock: refused AND recorded
    phx_os_sim_reset_violation(os);
    phx_os_mutex_lock(gpu);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 4096, 4096, &m), 1);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 2); CHECK(v->blocking_call && strcmp(v->blocking_call, "mem_alloc") == 0); }
    // sleep under a lock
    phx_os_sim_reset_violation(os);
    phx_os_sleep_us(os, 10);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 2); CHECK(strcmp(v->blocking_call, "sleep_us") == 0); }
    // a delay above the cap under a lock
    phx_os_sim_reset_violation(os);
    phx_os_delay_us(os, PHX_OS_MAX_DELAY_UNDER_LOCK_US + 1);
    { const auto *v = phx_os_sim_last_violation(os); CHECK(v && v->kind == 2); }
    phx_os_mutex_unlock(gpu);
    phx_os_mutex_free(gpu);
    // outside any lock all of these are fine
    phx_os_sim_reset_violation(os);
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 4096, 4096, &m), 0);
    phx_os_mem_free(os, m);
    phx_os_sleep_us(os, 10);
    phx_os_delay_us(os, PHX_OS_MAX_DELAY_UNDER_LOCK_US + 1);
    CHECK(phx_os_sim_last_violation(os) == nullptr);
}

// Strict mode aborts: a child process runs one violation and must die with SIGABRT. (The sim's abort is the
// point: a mistake is caught offline, not as a kernel panic.)
static void strictAborts() {
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        struct phx_os_pci_info info{};
        phx_os_ctx *os = phx_os_ctx_create(&info);       // strict_lock_order defaults to 1
        phx_os_mutex *gpu = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
        phx_os_mutex *client = phx_os_mutex_alloc(os, "client", PHX_OS_RANK_CLIENT);
        phx_os_mutex_lock(gpu); phx_os_mutex_lock(client);   // inversion: abort
        _exit(0);
    }
    int st = 0; CHECK_EQ(waitpid(pid, &st, 0), pid);
    CHECK(WIFSIGNALED(st));
    CHECK_EQ(WTERMSIG(st), SIGABRT);
}

int main() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 0;   // record, so the recorder can be asserted on
    phx_os_sim_configure(os, &cfg);
    legalOrderIsSilent(os);
    inversionsAreRecorded(os);
    blockingUnderLockIsRecorded(os);
    phx_os_ctx_destroy(os);
    strictAborts();
    printf("test_lock_order: OK\n");
    return 0;
}
