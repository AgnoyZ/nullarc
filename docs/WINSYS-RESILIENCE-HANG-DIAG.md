# Darwin RADV Winsys (`radv_r3n_winsys`) & Context Resilience / GPU Hang Diagnostics Hardening (Item 182 / P6-5)

Date: 2026-12-19
Scope: Strictly offline source audit, header-level hardening, and synthetic MIT ASan+UBSan regression tests. Zero live GPU/Metal/Vulkan submissions, zero live bundle/kext/EFI/NVRAM/SIP mutations, and `kKextBuild=36` / `PhxBringup` ABI contracts remain untouched.

## 1. Motivation

Post-mortem analysis of GPU ring hangs (such as the 2026-12-19 OpenSubdiv avatar-picker hang exhibiting `slowest submit so far 9514 ms`, `keep witness 159 NOT seen after 1000 ms`, and `completion witness missing; disabling backend`) highlighted two operational requirements:

1. **Deterministic post-hang containment and cleanup**: once a GPU submission fails, times out, or misses a completion witness, both the winsys BO/VA/CS layer and the Metal plugin context-resilience layer must refuse follow-up work idempotently without double-frees, VA leaks, handle reuse hazards, or secondary corruption.
2. **Structured, privacy-safe hang diagnostics**: emitting a single bounded structured `hang_diag:` line recording submit duration, wait budget, expected vs. observed witness sequence, queue kind, sticky refusal reason, `VkResult`, draw counts, and a sanitized last-draw tag allows root-causing future hangs quickly while preserving release-syslog visibility and scrubbing filesystem paths or private application data.

## 2. Audit Findings & Hardening

### 2.1 Darwin RADV Winsys (`src/winsys/radv_r3n_winsys.h`, `src/winsys/radv_r3n_winsys.cpp`)

All ABI structures (`RadvGpuInfo`, `RadvBo`, `RadvSharedSurface`, `R3N` UAPI, and `PhxBringup` `kKextBuild=36`) remain 100% compatible. Hardening fixes:

- **ReBAR calculation unsigned underflow**: `init()` previously evaluated `info.vram_size_bytes - 64 MiB` without checking `vram_size_bytes > 64 MiB`, underflowing on small-VRAM configurations. Guarded and made `init()` idempotent on repeated calls; masked `chip_id`/`chip_rev` to 16 bits when composing `pci_id`.
- **BO allocation & GPU VA bounds / overlap enforcement**:
  - Enforced 4 KiB page-alignment with overflow checks and `kRadvMaxBoSizeBytes` cap, validated memory domains against `kRadvValidDomains`, and capped active BOs at `R3N_MAX_BOS`.
  - Validated `gpu_va` page alignment, `gpu_va + size` 64-bit wrap, and non-overlap against all currently mapped BO VA ranges (`has_va_overlap`) both before creation and against the kernel-returned `allocated_size`.
  - Added failure unwinding (`new (std::nothrow)` -> unmap + `bo_free` on any error).
- **BO refcounting, double-free & leak prevention**:
  - Tracked every live `RadvBo*` in `tracked_bos_` with explicit reference counting (`add_bo_ref`, `bo_refcount`).
  - `free_bo()` ignores `nullptr`, foreign pointers, and already-freed pointers; decrements refcount before unmapping and freeing; zeroes BO fields prior to `delete`.
  - `~RadvR3nWinsys()` cleans up any remaining tracked BOs (`release_all_tracked_bos`) before closing selector-23 sharing, preventing leaked kernel handles/VAs on abrupt teardown.
- **Multi-IB / BO-list CS submission validation (`submit_cs` / `submit_ib`)**:
  - Enforced `ctx_id != 0`, `1 <= num_ibs <= R3N_MAX_IBS`, `num_bos <= R3N_MAX_BOS`, non-null `bo_list` when `num_bos > 0`, every BO in `bo_list` owned and live, `ip_type <= kRadvIpTypeMax`, 4-byte IB VA alignment, non-zero `size_dwords`, and `gpu_va + size_dwords * 4` non-wrap.
- **Fence wait & selector-23 cleanup**:
  - `wait_fence(0, ...)` returns `true` immediately; non-retired waits increment `fence_wait_timeouts` and transport errors increment `fence_wait_errors` inside `RadvWinsysStats`.
  - `share_open()` deletes any redundant caller-passed `Transport*` if already open (preventing leaks on idempotent open calls), and `share_release()` checks `share_available()` before issuing a release.

### 2.2 Upload Ring (`src/nmplugin/nvmtl_upload_ring.h`)

- **Wrapped-slot tail advancement bug**: when a slot wrapped to `offset == 0`, `length` stores `right_free_pad + aligned`. Previously `nvmtl_upring_advance_tail()` computed `r->tail = (s->offset + s->length) % r->capacity`, advancing `tail` by `pad + aligned` instead of `aligned`—skipping over subsequent live allocations placed immediately after the wrapped slot. Fixed to subtract the tail-end pad (`r->capacity - r->tail`) when retiring a wrapped slot at `offset == 0`.
- **Overflow, sequence wrap, and disable reset**:
  - `nvmtl_upring_align_up(0)` returns `0`; guarded `right_free + aligned`, `used` subtraction, `capacity == 0`, and `slot_head`/`slot_tail` bounds.
  - Prevented `next_seq` from wrapping to `0` across `UINT64_MAX` (`0` is the invalid sentinel).
  - Added `nvmtl_upring_reset_on_disable()` to cleanly clear in-flight slots on backend disable while advancing `next_seq` so stale `(slot, seq)` retirements from prior epochs are rejected.
  - Added `nvmtl_upring_check_invariants()` for deterministic offline verification.

### 2.3 Context Resilience, Refusal, Completion & Release Logging (`nvmtl_ctx_resilience.h`, `nvmtl_cmd_refusal.h`, `nvmtl_completion.h`, `nvmtl_log_failure.h`)

- **Idempotent post-disable refusal**:
  - Once `backend_latched_down` is set, repeated `nvmtl_ctx_resilience_on_vk_failure()`, `nvmtl_ctx_resilience_on_hang_diag()`, and `nvmtl_ctx_resilience_on_vk_success()` calls keep the backend disabled, preserve the original `latch_reason` and first hang diagnostic snapshot, and increment `post_disable_refusals` without re-counting `backend_disables`.
  - Added explicit sticky refusal codes in `nvmtl_cmd_refusal.h` (`NVMTL_REFUSE_WITNESS_MISSING`, `NVMTL_REFUSE_FENCE_TIMEOUT`, `NVMTL_REFUSE_CTX_BANNED`) plus `nvmtl_refusal_code_name()` and `nvmtl_refusal_is_sticky()`.
- **Bounded, privacy-safe structured hang diagnostics**:
  - Added `nvmtl_hang_diag_info_t`, `nvmtl_hang_diag_sanitize_tag()`, `nvmtl_hang_diag_format()`, and `nvmtl_ctx_resilience_on_hang_diag()`.
  - Output format:
    `hang_diag: queue=<kind> dur_ms=<ms> budget_ms=<ms> witness_exp=<seq> witness_obs=<seq> reason=<CODE> vk=<res> draws=<n> skipped=<n> last=<tag>`
  - Path separators (`/` or `\`) in `last_draw_summary` are automatically redacted (`last=redacted`), control/whitespace characters are scrubbed, and every output buffer (down to 1 byte) is guaranteed NUL-terminated.
- **Completion & release-log hardening**:
  - `nvmtl_cb_note_fault()` rejects `NVMTL_CB_FAULT_NONE` so a spurious zero fault cannot block the first real error; added C++ `<atomic>` compatibility wrapper in `nvmtl_completion.h` alongside existing C11 `<stdatomic.h>`.
  - `nvmtl_log_fault_word()` uses `strlen(word)` with null/empty guards instead of a hardcoded length `5`; `nvmtl_log_failure()` preserves `hang_diag:` and `disabling backend` messages in release syslog.

## 3. Offline Verification

All checks run offline with `nice -n 15` and `-j2` (zero live GPU submissions):

```sh
nice -n 15 make -j2 check-winsys-compile
nice -n 15 make -j2 test-winsys-resilience-hang-diag
nice -n 15 make -j2 check-nmplugin-compile
nice -n 15 make -j2 build/tests/test_r3n_abi build/tests/test_surf_share_client test-phase2-integration test-ctx-recovery
nice -n 15 python3 -B tests/test_nmplugin_upload_ring.py
nice -n 15 python3 -B tests/test_nmplugin_release_logging.py
nice -n 15 python3 -B tests/test_nmplugin_device_loss.py
python3 -B .github/scripts/privacy_audit.py
```

The new ASan+UBSan regression binary `tests/test_winsys_resilience_hang_diag.cpp` validates all winsys bounds/refcounts/VA-overlap/CS-list/cleanup paths, resilience transitions and idempotent post-disable refusals, upload ring wrapped-slot tail retirement and disable resets, and privacy-safe hang-diagnostic formatting.
