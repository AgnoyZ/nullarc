/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_phxn_c.h - Stage 2D: the pure-C PhxNativeABI transport.
 *
 * nvmtl_pm4_phxn_transport.h is a C++ header that keeps a 16-entry monotonic BO array; it was written for the
 * single-submission probes and fills up after 16 allocations. The async runtime needs a transport that can be
 * included from NVMTLDriver's ObjC/C umbrella, allocate many BOs (the 16-slot ring, its table BOs, the BO reuse
 * pool and shader BOs), place a BO in the kernel's high GPUVM window for a 32-bit descriptor-set pointer, look up
 * a BO's CPU mapping, and wait for one sequence number while other submissions are in flight.
 *
 * This is that transport: pure C11 + IOKit, thread-safe (one pthread_mutex_t protecting the BO table and the
 * connection; the blocking WAITSEQ call is made outside the lock so a retirement wait never stalls a submit).
 *
 * THE ABI SEQUENCE (unprivileged, selectors 0..8, verified on PhxBringup build 36):
 *   open       IOServiceOpen(PhxBringup, PHXN_UC_TYPE) -> HELLO -> QUERYINFO -> CTX(ALLOC_CTX)
 *   bo_alloc   BOCREATE -> IOConnectMapMemory64 -> GEMVA(MAP); the VA is placed inside the kernel-reported
 *              low or high window and never invented
 *   bo_free    IOConnectUnmapMemory64 -> GEMVA(UNMAP) -> BOFREE (the order the live probe uses)
 *   submit     SUBMIT (one IB on COMPUTE), returns the sequence number without waiting
 *   wait_seq   WAITSEQ; timeout 0 is a non-blocking query (the kernel returns immediately), a non-zero timeout
 *              blocks up to the ABI cap
 *
 * A NOTE ON WAITSEQ'S OUTPUT. The kernel's doWaitSeq returns { busy, retired, emitted }; the third word is the
 * latest emitted sequence, NOT the target asked about. The C++ probe header compared out[2] == seqno, which only
 * holds when the wait is for the newest submission. With multiple submissions in flight that test rejects a
 * genuinely retired target, so this transport decides retirement from { busy == 0 && retired >= seqno }.
 */
#ifndef NVMTL_PM4_PHXN_C_H
#define NVMTL_PM4_PHXN_C_H

#include <stdint.h>
#include <stddef.h>

#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nvmtl_phxn_c nvmtl_phxn_c;

typedef struct {
    uint64_t va_low_first;
    uint64_t va_low_last;
    uint64_t va_high_first;
    uint64_t va_high_last;
    uint32_t abi_version;
    uint32_t kext_build;
    uint32_t vmid;
    uint32_t max_bos;
    uint64_t vram_vis_total;
    uint64_t gtt_cap;
} nvmtl_phxn_c_info;

/* Open the connection, check HELLO and allocate a context. `err` (optional) receives a short reason on failure.
 * Returns 1 on success; *out is then owned by the caller and must be released with nvmtl_phxn_c_close. */
int nvmtl_phxn_c_open(nvmtl_phxn_c **out, char *err, size_t err_len);

/* Free every BO still live on this connection, close the user client and release the object. Safe on NULL. */
void nvmtl_phxn_c_close(nvmtl_phxn_c *c);

/* Read PHXN_SEL_QUERYINFO. Returns 1 on success. */
int nvmtl_phxn_c_query_info(nvmtl_phxn_c *c, nvmtl_phxn_c_info *out);

/* Learn and enable the kernel's high GPUVM window (PHXN_SEL_QUERYINFO va_high_first..va_high_last). Until this
 * succeeds, a high-window BO allocation is refused rather than guessed. Returns 1 on success. */
int nvmtl_phxn_c_enable_high_window(nvmtl_phxn_c *c);

/* Allocate a BO. `high` places it in the kernel's high window (0xFFFF8000_xxxxxxxx, required by a 32-bit
 * descriptor-set pointer); otherwise it is placed in the low window. `handle`, `gpu_va` and `out_size` are filled
 * on success. Returns 1 on success, 0 on any refusal (nothing leaked). Thread-safe. */
int nvmtl_phxn_c_bo_alloc(nvmtl_phxn_c *c, uint64_t size, uint32_t align, uint32_t domain, int high,
                          uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size);

/* Free one BO in the teardown order the hardware-proven probe uses: CPU unmap, GPUVM unmap, BOFREE. Returns 1 when
 * the BO was freed, 0 when it was not found or the kernel refused. Thread-safe. */
int nvmtl_phxn_c_bo_free(nvmtl_phxn_c *c, uint32_t handle);

/* The BO's CPU mapping (the IOConnectMapMemory64 pointer), or NULL when the handle is not live. Thread-safe. */
void *nvmtl_phxn_c_bo_cpu_map(nvmtl_phxn_c *c, uint32_t handle);

/* Number of BOs currently live on this connection (diagnostic / leak check). */
int nvmtl_phxn_c_bo_live_count(nvmtl_phxn_c *c);

/* The context id allocated at open. */
int nvmtl_phxn_c_ctx_id(nvmtl_phxn_c *c, uint32_t *ctx_id);

/* Borrowed numeric IOKit user-client connection handle (0 when closed). Does not transfer ownership. */
uint64_t nvmtl_phxn_c_connection(nvmtl_phxn_c *c);

/* Submit one IB on COMPUTE without blocking. Returns 1 and fills *seqno on success. */
int nvmtl_phxn_c_submit(nvmtl_phxn_c *c, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                        nvmtl_pm4_ip_type ip, uint64_t *seqno);

/* Wait for `seqno` up to timeout_ns (0 = non-blocking query). Returns 1 when the ABI call succeeded and writes
 * *retired = 1 when the sequence retired, 0 when it has not. Returns 0 when the ABI call itself failed. */
int nvmtl_phxn_c_wait_seq(nvmtl_phxn_c *c, uint64_t seqno, uint64_t timeout_ns, int *retired);

/* Non-blocking poll: wait_seq with a zero timeout. */
int nvmtl_phxn_c_poll_seq(nvmtl_phxn_c *c, uint64_t seqno, int *retired);

/* Fill a nvmtl_pm4_transport over this connection (low-window allocations). Returns 1 on success. */
int nvmtl_phxn_c_transport_ops(nvmtl_phxn_c *c, nvmtl_pm4_transport *out);

/* Adapters matching nvmtl_native_async_maps's callback signatures; `ctx` is the nvmtl_phxn_c pointer. */
int nvmtl_phxn_c_alloc_window_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                                 uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size);
void *nvmtl_phxn_c_map_cb(void *ctx, uint32_t handle);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_PM4_PHXN_C_H */
