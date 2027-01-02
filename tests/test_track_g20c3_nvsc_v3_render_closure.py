#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Strict compositor NVSC compile, Metal capture and mock GFX11 submission."""

import argparse
import os
from pathlib import Path
import tempfile

import test_item327_objc_integration as integration
from test_track_g12_quartzcore_ubershader import Bitcode, Metadata
from test_track_g20c1_strict_ws_runtime import checked
from test_track_g20d1_quartzcore_e2e_compile import scalable_vertex_fixture


def compositor_fragment(targets):
    """Packed float4 RT exports with two sparse texture/sampler pairs."""
    bc = Bitcode()
    names = ""

    def symbol(name):
        nonlocal names
        pair = len(names), len(name)
        names += name
        return pair

    void, ptr, i32, i8, i1, f32, vec4, i8p, ctor, ctor_array, ctor_fn, opaque, tex, pack, entry_fn = range(15)
    types = [(2,), (25, 0), (7, 32), (7, 8), (7, 1), (3,), (12, 4, f32),
             (8, i8, 2), (18, 0, i32, ptr, ptr), (11, 1, ctor), (21, 0, void),
             (6, 0), (8, opaque, 2), (18, 1, *([vec4] * targets)),
             (21, 0, pack, vec4, tex, tex, tex, tex)]
    source, bound, _, initialize, entry = range(5)
    undef_i8, zero_i8, true, null, priority, ctor_elem, ctor_arr, undef_pack, red, green = range(5, 15)
    ints = list(range(15, 31))
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, len(types))
            for record in types:
                bc.record(*record)
        bc.record(7, *symbol("source"), i8, 11, undef_i8 + 1, 3, 1, 1,
                  0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        bc.record(7, *symbol("bound"), i8, 10, zero_i8 + 1, 3, 1, 0)
        bc.record(7, *symbol("llvm.global_ctors"), ctor_array, 2, ctor_arr + 1, 2, 0, 0)
        bc.record(8, *symbol("initialize"), ctor_fn, 0, 0, 3, 0, 0, 2, *([0] * 10))
        bc.record(8, *symbol("fixed_frag_lpf_cpf"), entry_fn, *([0] * 16))
        with bc.block(11):
            bc.record(1, i8)
            bc.record(3)
            bc.record(4, 0)
            bc.record(1, i1)
            bc.record(4, 3)
            bc.record(1, ptr)
            bc.record(2)
            bc.record(1, i32)
            bc.record(4, 2 * 65535)
            bc.record(1, ctor)
            bc.record(7, priority, initialize, null)
            bc.record(1, ctor_array)
            bc.record(7, ctor_elem)
            bc.record(1, pack)
            bc.record(3)
            bc.record(1, vec4)
            one = 0x3F800000
            bc.record(22, one, 0, 0, one)
            bc.record(22, 0, one, 0, one)
            bc.record(1, i32)
            for value in range(len(ints)):
                bc.record(4, 2 * value)
        strings = ["air.arg_type_name", "air.arg_name", "float4", "air.render_target",
                   "air.fragment_input", "generated(9colorDv4_f)", "air.center", "air.perspective", "color",
                   "air.texture", "air.sampler", "air.location_index", "air.sample",
                   "texture2d<float, sample>", "sampler", "texture3", "texture15", "sampler1", "sampler7",
                   "uchar", "selector", *(f"color{i}" for i in range(targets))]
        with bc.block(15, 3):
            # METADATA_STRINGS record 35, with a VBR6 length table and string blob.
            lengths = Bitcode()
            for value in strings:
                lengths.vbr(len(value))
            lengths.align()
            length_table = bytes(lengths.data[4:])
            blob = length_table + "".join(strings).encode("ascii")
            bc.put(2, bc.width)
            bc.vbr(4, 5)
            bc.put(1, 1)
            bc.vbr(35, 8)
            for _ in range(2):
                bc.put(0, 1)
                bc.put(2, 3)
                bc.vbr(6, 5)
            bc.put(0, 1)
            bc.put(5, 3)
            bc.put(4, bc.width)
            bc.vbr(len(strings))
            bc.vbr(len(length_table))
            bc.vbr(len(blob))
            bc.align()
            for byte in blob:
                bc.put(byte, 8)
            bc.align()
            md = Metadata(bc)
            md.count = len(strings)
            num = {i: md.value(i32, ints[i]) for i in sorted(set(range(targets)) | {0, 1, 2, 3, 4, 7, 15})}

            def string(value):
                return strings.index(value) + 1

            type_key = string("air.arg_type_name")
            name_key = string("air.arg_name")
            float4 = string("float4")
            outputs = [md.node(string("air.render_target"), num[i], num[0], type_key, float4,
                               name_key, string(f"color{i}")) for i in range(targets)]
            inputs = [md.node(num[0], string("air.fragment_input"), string("generated(9colorDv4_f)"),
                              string("air.center"), string("air.perspective"), type_key, float4,
                              name_key, string("color"))]
            for param, slot, kind in [(1, 3, "texture"), (2, 15, "texture"), (3, 1, "sampler"), (4, 7, "sampler")]:
                access = [string("air.sample")] if kind == "texture" else []
                type_name = "texture2d<float, sample>" if kind == "texture" else "sampler"
                inputs.append(md.node(num[param], string(f"air.{kind}"), string("air.location_index"),
                                      num[slot], num[1], *access, type_key, string(type_name),
                                      name_key, string(f"{kind}{slot}")))
            md.named("air.fragment", md.node(md.value(ptr, entry), md.node(*outputs), md.node(*inputs)))
            md.named("air.function_constants", md.node(md.value(i8p, source), string("uchar"),
                                                       string("selector"), num[0], md.value(i1, true)))
        module_values = ints[-1] + 1
        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, module_values - source, i8, 1, 0)
            bc.record(44, module_values + 1 - bound, 1, 1, 0)
            bc.record(10)
        with bc.block(12):
            bc.record(1, 1)
            value = module_values + len(inputs)
            bc.record(20, value - bound, i8, 1, 0)
            bc.record(3, 1, i1, 0)
            value += 2
            # The ctor-folded value selects either the interpolant or red.
            bc.record(5, value - module_values, value - red, 1)
            color = value
            value += 1
            aggregate = undef_pack
            for rt in range(targets):
                bc.record(27, value - aggregate, value - (color if rt % 2 == 0 else green), rt)
                aggregate = value
                value += 1
            bc.record(10, value - aggregate)
    bc.strtab(names)
    return bytes(bc.data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    root = integration.ROOT
    compiler = os.environ.get("CC", "clang")
    mesa = Path(os.environ.get("MESA_DIR", Path.home() / "gpu/stage3-phase0/mesa-min"))
    mesa_build = Path(os.environ.get("MESA_BUILD", mesa / "build"))
    sanitizers = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    with tempfile.TemporaryDirectory(prefix="track-g20c3-") as directory:
        work = Path(directory)
        artifact = work / "strict"
        env = integration.clean_env({"HOME": directory, "TMPDIR": directory,
                                     "MESA_DIR": str(mesa), "MESA_BUILD": str(mesa_build)})
        checked(["sh", "tools/item328_native_standalone/build_strict.sh", artifact], env=env)
        dylib = artifact / "libnullarc_air_nir.dylib"
        if not dylib.is_file():
            raise RuntimeError("The real Mesa NIR/ACO compiler is required")
        fixtures = [work / name for name in ("vertex.bc", "fragment.bc", "fragment8.bc")]
        for path, data in zip(fixtures, (scalable_vertex_fixture(), compositor_fragment(3), compositor_fragment(8))):
            path.write_bytes(data)
        driver = work / "driver.m"
        driver.write_text('#include "NVMTLDevice.m"\n#include "test_wp_d_strict_windowserver_harness.m"\n')
        common = [compiler, "-arch", "x86_64", "-O1", "-g", "-Isrc/nmplugin", "-Itests"]
        standalone = ["-DNVMTL_NATIVE_STANDALONE=1", "-include", root / "tools/item328_native_standalone/strict_config.h"]
        objc = [*common, *sanitizers, "-fobjc-arc", "-Wno-protocol", "-Wno-incomplete-implementation"]
        driver_object = work / "driver.o"
        checked([*objc, *standalone, "-DITEM327_WP_D_INTEGRATION=1", "-c", driver, "-o", driver_object])
        objects = sorted(p for p in (artifact / "objects").glob("*.o") if p.name != "NVMTLDevice.o")
        sanitized_units = ("nvmtl_air_render_capture", "nvmtl_native_submit_bridge", "nvmtl_native_cmdsched", "nvmtl_native_device")
        if args.asan:
            for unit in ("nvmtl_air_render_capture", "nvmtl_native_cmdsched", "nvmtl_native_device"):
                checked([*common, *sanitizers, *standalone, "-std=c11", "-c", integration.SRC / f"{unit}.c",
                         "-o", artifact / "objects" / f"{unit}.o"])
        binary = work / "render_closure"
        checked([*objc, root / "tests/test_track_g20c3_nvsc_v3_render_closure.m", driver_object, *objects,
                 "-framework", "CoreFoundation", "-framework", "Foundation", "-framework", "IOKit",
                 "-framework", "IOSurface", "-framework", "Metal", "-lc++", "-o", binary])
        env.update(ASAN_OPTIONS="halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1")
        print(checked([binary, dylib, *fixtures], env=env), end="")
        if args.asan:
            leak_objects = []
            for unit in ("nvmtl_air_render_capture", "nvmtl_native_cmdsched", "nvmtl_native_device"):
                obj = work / f"{unit}-leaks.o"
                checked([*common, *standalone, "-std=c11", "-c", integration.SRC / f"{unit}.c", "-o", obj])
                leak_objects.append(obj)
            plain_driver = work / "driver-leaks.o"
            plain_objc = [*common, "-fobjc-arc", "-Wno-protocol", "-Wno-incomplete-implementation"]
            checked([*plain_objc, *standalone, "-DITEM327_WP_D_INTEGRATION=1", "-c", driver, "-o", plain_driver])
            plain_objects = [obj for obj in objects if obj.stem not in sanitized_units]
            leak_binary = work / "render_closure_leaks"
            checked([*plain_objc, root / "tests/test_track_g20c3_nvsc_v3_render_closure.m", plain_driver,
                     *plain_objects, *leak_objects, "-framework", "CoreFoundation", "-framework", "Foundation",
                     "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal", "-lc++", "-o", leak_binary])
            print(checked(["/usr/bin/leaks", "--atExit", "--", leak_binary, dylib, *fixtures], env=env), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
