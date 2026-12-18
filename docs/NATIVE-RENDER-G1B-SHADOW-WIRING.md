# Native Render G1b — Read-Only Opt-In Shadow Dry-Run Profiler Wiring (Item 150)

**Status:** Complete (100% offline code, ASan+UBSan unit test suite, and full `NVMTLDriver.bundle` link verification; **0 live system mutations, 0 GPU submissions, 0 render behavior changes**).

Builds directly on:
- `src/nmplugin/nvmtl_native_render_g1_plan.{h,c}` (G1 fail-closed eligibility classifier, barrier & batch planner),
- `src/nmplugin/nvmtl_native_render_g1_exec.{h,c}` (G1a standalone PM4 executor & `nvmtl_g1_shadow_profile_t` dry-run profiler).

---

## 1. File Ownership & Deliverables

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_g1_shadow.h` | Pure-C11 thread-safe shadow profiler aggregator API, cached atomic env gate (`nvmtl_g1_shadow_enabled()`), per-encoder capture struct (`nvmtl_g1_shadow_encoder_t`), and Metal enum/blend/archetype mapping helpers. |
| `src/nmplugin/nvmtl_native_render_g1_shadow.c` | Thread-safe mutex-guarded aggregator wrapping `nvmtl_g1_classify_pass()` and `nvmtl_g1_shadow_profile_record_pass()`, periodic & `atexit()` sanitized one-line summary emission. |
| `src/nmplugin/NVMTLObjects.m` | Minimal read-only opt-in shadow hooks inside `NVMTLRenderCommandEncoder` and `NVMTLCommandBuffer` (`renderCommandEncoderWithDescriptor:` & `nvmtlRecordDrawable:presentation:` only; Blit & Compute untouched). |
| `src/nmplugin/build.sh` | Compiles and links `nvmtl_pm4_gfx11_render.c`, `nvmtl_native_render_g1_plan.c`, `nvmtl_native_render_g1_exec.c`, and `nvmtl_native_render_g1_shadow.c` into `NVMTLDriver.new`. |
| `tests/test_native_render_g1_shadow.c` | Standalone ASan+UBSan unit test suite (**90 assertions**: disabled-default zero-allocation gate, G1a/G1b/fallback classification, periodic interval throttling & top-3 fallback ranking, enum/blend/archetype mappers, draw overflow fail-closed check, and 4-thread concurrency stress). |
| `docs/NATIVE-RENDER-G1B-SHADOW-WIRING.md` | This design, usage, and verification record. |

---

## 2. Strict Safety & Zero-Overhead Invariants

1. **Default Disabled = Single Cached Atomic Branch (`0` allocations, `0` behavioral change):**
   - `NVMTL_RENDER_SHADOW_PROFILE` is unset (`0`) by default.
   - `nvmtl_g1_shadow_enabled()` performs a single `__atomic_load_n(&nvmtl_g1_shadow_state_cached, __ATOMIC_ACQUIRE)` fast-path check after first initialization.
   - When disabled, `e->_g1Shadow` remains `NULL`, zero shadow structs are allocated, zero render descriptors or pipelines are inspected, and every encoder method executes a single `if (_g1Shadow)` branch that is never taken.
2. **100% Read-Only Telemetry When Enabled:**
   - Setting `NVMTL_RENDER_SHADOW_PROFILE=1` configures the internal G1 gate strictly in `NVMTL_G1_BACKEND_SHADOW` mode (`execute_native` is ALWAYS `0`; `NVMTL_G1_BACKEND_NATIVE` is never selected by this module).
   - Hooks strictly mirror read-only metadata (color attachment 0 format/dimensions/load/store/sampleCount/IOSurface linearity/surfshare status, depth/stencil presence, bound pipeline blend/writeMask/archetype, viewport/scissor, fragment textures/samplers, vertex/index buffers, visibility/counter usage, and draw counts).
   - Never alters a single rendered pixel, Vulkan command buffer, pipeline object, or RADV submission.
3. **Bounded, Sanitized Summary Logging:**
   - Controlled by `NVMTL_RENDER_SHADOW_LOG_EVERY=<N>` (default `300` passes; `0` suppresses periodic logs and emits only on process exit; clamped at `1000000`).
   - Emits a single sanitized line via `nvlog` (in `NVMTLDriver`) or configurable sink/stderr (in standalone tests) on every `N`th finalized pass and on process exit (via `atexit()` if any passes were observed):
     ```text
     g1_shadow(periodic): passes=210/300 (70.0% g1a=180 g1b=30) draws=640/812 (78.8%) est_pm4_dw=98420 (max_pass=1120) top3_fallback=[tiled_surface:52,depth_stencil:28,unsupported_shader:14] frames=48
     ```
   - Never emits PII, host paths, user names, or raw shader IR.

---

## 3. Environment Variables

| Variable | Default | Meaning |
| --- | --- | --- |
| `NVMTL_RENDER_SHADOW_PROFILE` | `0` (unset) | Set to `1` to enable read-only G1 shadow dry-run profiling on `NVMTLRenderCommandEncoder`. Any other value stays disabled (fail-closed). |
| `NVMTL_RENDER_SHADOW_LOG_EVERY` | `300` | Emit one sanitized summary line every `N` finalized render passes (`0` = exit-only summary). Prevents log spam in high-frequency compositors such as `WindowServer`. |
| `NVMTL_RENDER_SHADOW_ALLOW_G1B` | `1` | Controls whether the shadow classifier evaluates G1b tier eligibility (BGR10A2/RGBA16F, rounded-rect/blur/masked quad) alongside G1a (`0` restricts shadow eligibility measurement to G1a only). |

---

## 4. Offline Verification Results

All checks below ran strictly offline (CPU-only ASan+UBSan and offline bundle link check; **0 GPU submissions, 0 live system mutations**):

1. **New G1b Shadow ASan+UBSan Unit Suite:**
   ```sh
   nice -n 15 clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
     -fno-sanitize-recover=all -Isrc/nmplugin \
     tests/test_native_render_g1_shadow.c \
     src/nmplugin/nvmtl_native_render_g1_shadow.c \
     src/nmplugin/nvmtl_native_render_g1_exec.c \
     src/nmplugin/nvmtl_native_render_g1_plan.c \
     src/nmplugin/nvmtl_pm4_gfx11_render.c \
     src/nmplugin/nvmtl_pm4_gfx11_tex.c \
     src/nmplugin/nvmtl_pm4_compute.c \
     -lm -lpthread -o /tmp/test_native_render_g1_shadow && /tmp/test_native_render_g1_shadow
   ```
   Result: **`90 passed, 0 failed`**.
2. **Existing G1a Executor & Regression Suites:**
   - `tests/test_native_render_g1_exec.c` (ASan+UBSan): PASS.
   - `make test-native-render-g1-plan test-native-blit test-native-compute-backend`: PASS.
3. **Full `NVMTLDriver.bundle` Offline Link Check:**
   - `nice -n 15 src/nmplugin/build.sh`: compiles all pure-C11 translation units with `-Wall -Wextra -Werror` (0 warnings) and links `NVMTLDriver.new` cleanly with 0 new warnings in `NVMTLObjects.m`.
4. **Privacy Audit:**
   - `python3 .github/scripts/privacy_audit.py --diff origin/main`: **0 violations**.

---

## 5. Rollback

Because the feature is strictly opt-in and defaults to off (`NVMTL_RENDER_SHADOW_PROFILE=0`), disabling it at runtime requires only unsetting `NVMTL_RENDER_SHADOW_PROFILE` (no binary change). Full source rollback is reverting the single PR commit on `AgnoyZ/native-render-g1b-shadow-wiring`.
