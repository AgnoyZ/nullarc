// SPDX-License-Identifier: MIT
// Sim-only extensions to os_iface (backend_sim.cpp). Never compiled into a kext: the kernel build never defines
// PHX_OS_SIM and never lists this header. Tests use it to drive the fake clock, install MMIO hooks, inject the EFI
// map, toggle the dirty-cache model, and read back the leak and violation recorders.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// The WC window on the simulated carve-out: the host address a CPU store goes through. Close it with the exact
// range written; with the dirty-cache model on, the bytes are invisible to the GPU until WB_INV over the same range.
uint8_t *phx_os_sim_wc_window(phx_os_ctx *ctx, uint64_t offset, uint64_t bytes);
void     phx_os_sim_wc_window_close(phx_os_ctx *ctx, const void *kva, uint64_t bytes);

void     phx_os_sim_set_efi_map(phx_os_ctx *ctx, const struct phx_os_efi_desc *descs, uint32_t count);
void     phx_os_sim_reset_violation(phx_os_ctx *ctx);
// The HDP flush dword the WC_DRAIN op writes (the kext's phx-hdp-flush-dword; default 0xE4D on the 780M).
void     phx_os_sim_set_hdp_flush_dword(phx_os_ctx *ctx, uint32_t reg);
// The HDP-before-doorbell assert (the live gpuSubmit does hdpFlush() right before the doorbell write, L936-945):
// a write to a register declared a doorbell with no WC_DRAIN since the previous doorbell write is counted in
// doorbell_without_hdp and recorded as a kind-3 violation.
void     phx_os_sim_doorbell_reg(phx_os_ctx *ctx, uint32_t reg);
void     phx_os_sim_set_ring(phx_os_ctx *ctx, volatile uint32_t *ringBase);   // what WC_DRAIN's read-back touches
uint32_t phx_os_sim_doorbell_without_hdp(phx_os_ctx *ctx);
uint32_t phx_os_sim_sysctl_count(phx_os_ctx *ctx);
uint32_t phx_os_sim_timer_fired(phx_os_ctx *ctx, void *timer);
uint32_t phx_os_sim_dirty_lines(phx_os_ctx *ctx);
uint32_t phx_os_sim_wc_windows(phx_os_ctx *ctx);
uint32_t phx_os_sim_wc_closed_dirty_lines(phx_os_ctx *ctx);   // lines still dirty when a WC window closed: the bug pattern
void     phx_os_sim_reset_wc_closed_dirty_lines(phx_os_ctx *ctx);
// Marks an open WC_ALIAS window as read-only (the S4 save reads the carve-out through it): its lines were never
// stored to, so closing it publishes nothing and counts no dirty close.
void     phx_os_sim_wc_window_readonly(phx_os_ctx *ctx, phx_os_mem *window);
uint32_t phx_os_sim_log_dump(phx_os_ctx *ctx, char *out, uint32_t cap);
uint32_t phx_os_sim_log_dropped(phx_os_ctx *ctx);
// A deterministic "the GPU advanced time" helper for watchdog tests: advances the clock without a thread sleeping.
void     phx_os_sim_step(phx_os_ctx *ctx, uint64_t ns);

#ifdef __cplusplus
}
#endif
