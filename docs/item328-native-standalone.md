# Item 328 — independent strict native standalone artifact and closure audit

- **Status:** CPU-only dedicated build script/config/test/doc beyond the Item
  326 integration. Builds a production `NVMTLDriver.strict` Mach-O bundle from
  the existing production Objective-C umbrella (`NVMTLDevice.m`) and the full
  production native backend object set, with the dedicated
  `tools/item328_native_standalone/strict_config.h` configuration
  (`NVMTL_NATIVE_STANDALONE=1`). No GPU/Metal device is opened, no IOKit device
  is opened, no GPU submission/deployment/reboot/install occurs, and no hardware
  or pixel output is claimed.
- **Base:** `origin/main` `b8d39de` (#282 Item 326), branch
  `AgnoyZ/item328-native-standalone`. The Item 327 interpolation module audit
  belongs to 2M; this work does not touch it or its files.
- **Not changed:** `NVMTLDevice.m`, the AIR decoder/gateway/strict loader/render
  capture or interpolation sources, public `Makefile`, public CI registration
  (`tools/nullarc_offline_ci.py` / `.github/`), and existing audit scripts
  (`tools/audit_native_g2_dependencies.py`). Three production files carry only
  compile-time-guarded strict exclusions (reported on the task card before
  editing; default build defines no macro and is unchanged).

## 1. Actual dependency chain and first hard-dependency removal

The production plugin built by `src/nmplugin/build.sh` already had only
macOS system frameworks/libraries in `otool -L`, but its translation unit
still compiled and could dynamically load forbidden legacy edges:

| Edge | Source anchor | Strict standalone compile-time result |
|---|---|---|
| Vulkan/Turnip ICD + loader (`libvulkan*.dylib`, `NVMTL_ICD_LIB`/`NVMTL_LOADER`, NVK SASS dlopen) | `src/nmplugin/nvmtl_vk.c` | `NVMTL_LOADER`, `nvmtl_vk_icd_json`, `nvmtl_icd_lib_path`/`NVMTL_ICD*`, `nvmtl_vk_initialize` loader body and `nvmtl_vk_cmd_dispatch_sass` NVK dlopen are not compiled; strict `nvmtl_vk_init()` returns `-1`, SASS dispatch returns `-3` |
| metal2vulkan translator (`libnvmtl_translate.dylib`) | `src/nmplugin/NVMTLLibraryLoad.m` | `NVMTL_XLATE_LIB`/cache tag and `nvmtl_xlate_ready()` dlopen/dlsym body are not compiled; strict `nvmtl_xlate_ready()` returns `0`; `nvmtl_air_strict_enabled()` is compile-time `1` |
| `air-opt` subprocess | `src/nmplugin/NVMTLLibraryLoad.m` | `NVMTL_AIR_OPT` and `posix_spawn` path are not compiled; strict `nvmtl_run_air_opt()` returns `NO` |
| `air-runtime/libLLVM.dylib` cold decode | `src/nmplugin/NVMTLLibraryLoad.m` | LLVM reader declarations/loader/in-memory path are not compiled; strict `nvmtl_air_in_memory()` returns `nil` |
| Apple GPUCompiler `libLLVM.dylib` GL lowering | `src/nmplugin/NVMTLGL.m` | `NVGL_LLVM`/`NVGL_PLUGIN` and indirect dlopen/dlsym body are not compiled; strict `nvmtl_gl_ready()` returns `NO` |
| Native AIR `libnullarc_air_nir.dylib` (allowed production backend) | `src/nmplugin/nvmtl_air_nir_loader.c` | Kept: NIR/ACO compiler built from Mesa static archives (`tools/stage3_air_nir_poc/build_dylib.sh`), exact 6 exports and 3 system deps |

The first forbidden hard edge encountered by the legacy load order (the
Vulkan/Turnip loader in `nvmtl_vk_initialize` and the translator/`air-opt`/
libLLVM cold path in `NVMTLLibraryLoad.m`) is removed at compile time for the
strict artifact, not hidden, renamed, statically bundled, stubbed, or replaced
by a fallback. The `<vulkan/vulkan_core.h>` include remains a compile-time
header-only dependency of the production ObjC source (no Vulkan library link
and no runtime loader edge); this is explicitly not a Vulkan/Turnip runtime
dependency. The native AIR backend remains the only dynamically loaded
production compiler dependency and is verified separately.

## 2. Dedicated build script, configuration and artifacts

```sh
MESA_DIR="$HOME/gpu/stage3-phase0/mesa-min" \
nice -n 15 sh tools/item328_native_standalone/build_strict.sh \
  "$HOME/gpu/Vulkan-Headers/include" build/item328_native_standalone
```

- `tools/item328_native_standalone/strict_config.h` — force-included only by
  the strict build; defines `NVMTL_NATIVE_STANDALONE=1` and rejects any other
  value.
- `tools/item328_native_standalone/build_strict.sh` — sequential (`nice -n 15`,
  single compile job) build of the production ObjC umbrella and the full
  production TU list mirrored from `src/nmplugin/build.sh` (verified equal by
  the test). It emits:
  - `NVMTLDriver.strict` (production Mach-O bundle, system frameworks only),
  - `objects/` (all compiled objects retained for provenance checks),
  - `manifest.tsv` (`kind/name/origin/sha256/source_sha256` for every object,
    artifact and — when `MESA_DIR` is set — the 8 Mesa static archives),
  - optional `libnullarc_air_nir.dylib` via the existing production
    `tools/stage3_air_nir_poc/build_dylib.sh` (use `mesa-min`; the full `mesa`
    build's `libamd_common.a` pulls `darwin_ac_darwin_iokit.c.o` and fails the
    no-IOKit production link).
- No `-lvulkan`, `-lLLVM`, `-force_load`/`-all_load`, archive copy or
  `install_name_tool` step exists in the strict recipe.

## 3. Artifact closure verification (CPU-only, no-GPU runtime load)

`nice -n 15 python3 -B tests/test_item328_native_standalone.py` performs:

1. **Object provenance:** every `objects/*.o` has a manifest source under
   `src/` with matching current-source SHA-256 and object SHA-256, is an
   x86_64 Mach-O `OBJECT`, and contains no forbidden loader string/undefined
   symbol. The object source set exactly equals the production `build.sh` TU
   list plus the ObjC umbrella.
2. **Archive provenance (when `MESA_DIR` is set):** the 8 Mesa archive paths
   and SHA-256 values match `manifest.tsv`; `ar -t` members contain no
   `llvm`/`radv`/`vulkan`/`turnip`/`ac_darwin_iokit` objects. The native dylib
   exports exactly 6 `nullarc_air_nir_*` symbols, has only system/self
   dependencies, and imports no `dlopen`/`dlsym`/`posix_spawn`.
3. **Mach-O recursive link and symbols:** recursive `otool -L` traversal of
   the strict bundle and native dylib (system prefixes terminal, no rpath /
   weak / re-export load commands, self `@rpath` install name only for the
   native dylib), `nm -u` forbidden-symbol rejection (strict bundle has no
   `posix_spawn` import; `dlopen`/`dlsym` remain only for the allowed native
   backend/video runtime), required production exports present (>500 exported
   symbols), and forbidden string-literal scan (`libvulkan*`, `libLLVM`,
   `libnvmtl_translate`, `air-runtime/libLLVM`, `/air-opt`, `GPUCompiler`,
   `metal2vulkan`, `turnip`, `LLVM*` API names).
4. **No-GPU runtime load probe** (`tests/item328_strict_load_probe.m`):
   `dlopen(NVMTLDriver.strict, RTLD_NOW|RTLD_LOCAL)` in a separate process,
   images recorded with `_dyld_register_func_for_add_image`, then executed
   `objc_getClass("NVMTLDevice")`, strict gate exact-`"1"`, `nvmtl_vk_init()`
   fail-closed (`-1`), production `nvmtl_air_strict_air_to_text()` on the
   hand-authored constant fragment fixture, production ObjC
   `nvmtl_compile_library_entry()` and `nvmtl_air_strict_compile_expected()`.
   `NVMTL_AIR_STRICT` is explicitly unset so the artifact's compile-time strict
   mode is tested, not an environment toggle. With `MESA_DIR` set the native
   positive loads the real `libnullarc_air_nir.dylib` and produces a `NVSC`
   blob/ISA; without it strict compile fails closed. Apple's system Metal
   framework may cause dyld to load system GPUCompiler utility dylibs
   (`libGPUCompilerUtils`/`libllvm-flatbuffers`) at process load; these are
   not the forbidden `libLLVM`/driver loader edges and are not caused by the
   artifact's loader code.
5. **Missing dependency negative:** `NVMTL_AIR_NIR_DYLIB` points to a missing
   path; both compile entries return nil/refusal with a non-empty error, no
   ISA/blob, no native image, no `libLLVM`/`libvulkan`/translator/`air-opt`
   image, and no `vkCreateInstance`/`LLVMContextCreate`/`nvmtl_translate`
   symbol available.
6. **Forbidden fallback negative:** a temporary trap dylib built from
   `tests/item328_trap_dylib.c` (constructor writes a marker if loaded) is
   copied under `libvulkan*.dylib`/`libLLVM.dylib`/`libnvmtl_translate.dylib`
   names next to a copy of the strict bundle and placed on `DYLD_LIBRARY_PATH`;
   legacy env knobs (`NVMTL_ICD_LIB`, `NVMTL_NVK_DYLIB`, `NVMTL_VENDOR_COMPILER=1`,
   `NVMTL_VENDOR_PLUGIN_PATH`, `NVMTL_COMPUTE_BACKEND=native`,
   `NVMTL_AIR_COMPILER=nir`) are set while the native dependency is missing.
   The probe still fails closed, the trap marker stays absent, and no
   forbidden/trap image is loaded.

## 4. Verification record (this workspace, CPU-only)

- `nice -n 15 sh tools/item328_native_standalone/build_strict.sh ...` with
  `MESA_DIR=$HOME/gpu/stage3-phase0/mesa-min` and Vulkan headers: **exit 0**;
  `NVMTLDriver.strict` 2.3 MiB, 59 objects, `otool -L` only CoreFoundation,
  Foundation, IOKit, IOSurface, Metal, `libc++.1.dylib`, `libobjc.A.dylib`,
  `libSystem.B.dylib`; `nm -u` only `_dlopen`/`_dlsym` dynamic-loader imports;
  zero forbidden string literals; `libnullarc_air_nir.dylib` 14.3 MB, exact 6
  exports, system deps only (`libc++.1`, `libSystem.B`, `libz.1`).
- `nice -n 15 python3 -B tests/test_item328_native_standalone.py` (with
  `MESA_DIR=$HOME/gpu/stage3-phase0/mesa-min`): **PASS (6812 checks)**;
  decode/missing/native/forbidden probe modes all report `failures=0`
  (decode 372 checks, native 376 checks with the real native backend; 344
  dyld images in native mode and no forbidden image; trap marker absent).
- No GPU/Vulkan/Metal device execution, no submission, no deployment/reboot,
  no hardware acceptance claim. This is CPU-only offline artifact closure;
  live driver behavior and pixels are not claimed.

## 5. Limitations

- `NVMTLDevice.m` still includes `<vulkan/vulkan_core.h>` at compile time and
  links the system `Metal`/`IOKit` frameworks; only the runtime
  Vulkan/Turnip/translator/LLVM loader edges are eliminated from the strict
  artifact. The internal production function names for legacy paths remain
  exported for ObjC callers but their loader bodies are compiled out and the
  strict entry points fail closed.
- Native backend build requires an external Mesa checkout/build
  (`MESA_DIR`/`MESA_BUILD`); without it the native positive case is skipped
  (never replaced by a stub) and the artifact/negative checks still run.
- Privacy audit and full hardware acceptance remain separate owner-gated steps;
  no secrets, host paths or live-state values are committed by this change.
