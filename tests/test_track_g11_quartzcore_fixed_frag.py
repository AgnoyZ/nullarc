#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only regression for typed function constants and QuartzCore G12 refusal."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"
QUARTZCORE = Path("/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib")

HARNESS = r'''
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_nir_fc_encode.h"
#include "nvmtl_air_nvsc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int failures;
#define CHECK(v) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); } } while (0)
#define CHECK_EQ(a, b) do { long long av = (long long)(a), bv = (long long)(b); checks++; if (av != bv) { failures++; fprintf(stderr, "FAIL line %d: %s=%lld expected %lld\n", __LINE__, #a, av, bv); } } while (0)

uint32_t nvmtl_air_nir_fc_type_from_mtl_datatype(uint32_t type)
{
    switch (type) {
    case 49u: return NULLARC_AIR_NIR_FC_TYPE_UINT8;
    case 50u: return NULLARC_AIR_NIR_FC_TYPE_UINT8X2;
    case 52u: return NULLARC_AIR_NIR_FC_TYPE_UINT8X4;
    case 53u: return NULLARC_AIR_NIR_FC_TYPE_BOOL;
    default: return NULLARC_AIR_NIR_FC_TYPE_NONE;
    }
}

uint32_t nvmtl_air_nir_fc_type_bytes(uint32_t type)
{
    switch (type) {
    case NULLARC_AIR_NIR_FC_TYPE_BOOL:
    case NULLARC_AIR_NIR_FC_TYPE_UINT8: return 1u;
    case NULLARC_AIR_NIR_FC_TYPE_UINT8X2: return 2u;
    case NULLARC_AIR_NIR_FC_TYPE_UINT8X4: return 4u;
    default: return 0u;
    }
}

int nvmtl_isa_sha256_bytes(const uint8_t *bytes, size_t size, uint8_t out[32])
{
    (void)bytes; (void)size; memset(out, 0, 32u); return 0;
}

static void check_typed_xc_descriptor_payloads(void)
{
    CHECK(nvmtl_air_nvsc_is_quartzcore_compositor(
        NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR,
        sizeof(NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR) - 1u));
    CHECK(!nvmtl_air_nvsc_is_quartzcore_compositor(
        "x" NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR,
        sizeof(NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR)));
    uint8_t enabled = 0xfeu;
    uint8_t mode = 0x2au;
    uint8_t opcodes[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    uint8_t ext[2] = {0x55u, 0x66u};
    const nvmtl_air_nir_fc_entry entries[] = {
        {0u, 53u, &enabled, 1u},
        {4u, 49u, &mode, 1u},
        {59u, 52u, opcodes, 4u},
        {61u, 50u, ext, 2u},
    };
    nullarc_air_nir_fc_spec_t specs[4];
    uint32_t count = 0u;
    char canonical[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
    char diagnostic[160];
    CHECK_EQ(nvmtl_air_nir_fc_encode(entries, 4u, specs, 4u, &count, canonical,
                                     sizeof canonical, NULL, diagnostic, sizeof diagnostic), 0);
    CHECK_EQ(count, 4u);
    CHECK_EQ(specs[0].index, 0u);
    CHECK_EQ(specs[0].data_type, NULLARC_AIR_NIR_FC_TYPE_BOOL);
    CHECK_EQ(specs[0].byte_size, 1u);
    CHECK_EQ(specs[0].value[0], 1u);
    CHECK_EQ(specs[1].index, 4u);
    CHECK_EQ(specs[1].data_type, NULLARC_AIR_NIR_FC_TYPE_UINT8);
    CHECK_EQ(specs[1].value[0], 0x2au);
    CHECK_EQ(specs[2].index, 59u);
    CHECK_EQ(specs[2].data_type, NULLARC_AIR_NIR_FC_TYPE_UINT8X4);
    CHECK_EQ(specs[2].byte_size, 4u);
    CHECK(memcmp(specs[2].value, opcodes, sizeof opcodes) == 0);
    CHECK_EQ(specs[3].index, 61u);
    CHECK_EQ(specs[3].data_type, NULLARC_AIR_NIR_FC_TYPE_UINT8X2);
    CHECK_EQ(specs[3].byte_size, 2u);
    CHECK(memcmp(specs[3].value, ext, sizeof ext) == 0);
    CHECK(strstr(canonical, "FC1|0:1:01|4:9:2a|59:12:11223344|61:10:5566") != NULL);

    const nvmtl_air_nir_fc_entry unsupported = {7u, 999u, &mode, 1u};
    CHECK(nvmtl_air_nir_fc_encode(&unsupported, 1u, specs, 4u, &count, canonical,
                                  sizeof canonical, NULL, diagnostic, sizeof diagnostic) < 0);
    CHECK(strstr(diagnostic, "unsupported Metal MTLDataType") != NULL);
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END)) return NULL;
    const long length = ftell(file);
    if (length <= 0 || fseek(file, 0, SEEK_SET)) { fclose(file); return NULL; }
    uint8_t *bytes = malloc((size_t)length);
    if (!bytes || fread(bytes, (size_t)length, 1u, file) != 1u) { free(bytes); fclose(file); return NULL; }
    fclose(file);
    *size = (size_t)length;
    return bytes;
}

static void check_quartzcore_g12_boundary(const char *path)
{
    size_t size = 0u;
    uint8_t *air = read_file(path, &size);
    CHECK(air != NULL);
    if (!air) return;
    nvmtl_air_sem_module_t *module = calloc(1u, sizeof *module);
    CHECK(module != NULL);
    if (!module) { free(air); return; }

    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t error = {0};
    const int decoded = nvmtl_air_fragment_static_init_decode(air, size, &info, module, &error);
    CHECK_EQ(decoded, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    CHECK_EQ(error.block_id, 12u);
    CHECK_EQ(error.record_code, 29u);
    CHECK_EQ(error.bit_offset, 188878u);

    nvmtl_air_gateway_result_t result = {0};
    nvmtl_air_gateway_diag_t diag = {0};
    const int admitted = nullarc_air_gateway_bytes_to_text_auto(air, size, 0u, NULL, NULL, 0u, &result, &diag);
    /* Track G20-D2: the gateway now admits the installed fixed_frag_lpf_cpf
     * wrapper through the bounded scalable compositor fragment guard and emits
     * the static-init marker text; typed function-constant specialization and
     * GFX11/NVSC v3 compilation happen in the strict compile step. */
    CHECK_EQ(admitted, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.decode_status, 0);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK(result.text != NULL);
    CHECK_EQ(result.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK(strcmp(result.entry_name, "fixed_frag_lpf_cpf") == 0);
    CHECK_EQ(result.text_len, strlen(NVMTL_AIR_NVSC_STATIC_INIT) + 1u);
    CHECK(strncmp(result.text, NVMTL_AIR_NVSC_STATIC_INIT, strlen(NVMTL_AIR_NVSC_STATIC_INIT)) == 0);
    nullarc_air_gateway_free(&result);

    error = (nvmtl_air_decode_error_t){0};
    CHECK(nvmtl_air_fragment_static_init_decode(air, size - 1u, &info, module, &error) < 0);
    CHECK(error.status < 0);
    free(module);
    free(air);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    check_typed_xc_descriptor_payloads();
    check_quartzcore_g12_boundary(argv[1]);
    printf("test_track_g11_quartzcore_fixed_frag: checks=%d failures=%d\n", checks, failures);
    return failures != 0;
}
'''

DESCRIPTOR_HARNESS = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static int checks;
static int failures;
#define CHECK(v) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); } } while (0)

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    CHECK(bundle != NULL);
    Class device_class = NSClassFromString(@"NVMTLDevice");
    CHECK(device_class != Nil);
    if (!bundle || !device_class) return 1;

    id<MTLDevice> device = [device_class alloc];
    NSData *metallib = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
    CHECK(metallib.length > 0u);
    dispatch_data_t data = dispatch_data_create(metallib.bytes, metallib.length,
        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    CHECK(library != nil && error == nil);
    if (!library) return 1;

    uint32_t zero = 0u;
    MTLFunctionConstantValues *valid_values = [MTLFunctionConstantValues new];
    [valid_values setConstantValue:&zero type:MTLDataTypeUInt atIndex:0u];
    [valid_values setConstantValue:&zero type:MTLDataTypeUInt atIndex:1u];
    MTLFunctionDescriptor *valid = [MTLFunctionDescriptor new];
    valid.name = @"GPUPass";
    valid.specializedName = @"Xc";
    valid.constantValues = valid_values;
    id<MTLFunction> function = [library newFunctionWithDescriptor:valid error:&error];
    CHECK(function != nil && error == nil);
    CHECK([function.name isEqualToString:@"Xc"]);

    MTLFunctionConstantValues *missing_values = [MTLFunctionConstantValues new];
    [missing_values setConstantValue:&zero type:MTLDataTypeUInt atIndex:0u];
    MTLFunctionDescriptor *missing = [MTLFunctionDescriptor new];
    missing.name = @"GPUPass";
    missing.specializedName = @"Xc";
    missing.constantValues = missing_values;
    error = nil;
    CHECK([library newFunctionWithDescriptor:missing error:&error] == nil);
    CHECK(error != nil);
    CHECK([error.localizedDescription containsString:@"missing required values"]);

    float wrong_type = 0.0f;
    MTLFunctionConstantValues *typed_values = [MTLFunctionConstantValues new];
    [typed_values setConstantValue:&zero type:MTLDataTypeUInt atIndex:0u];
    [typed_values setConstantValue:&wrong_type type:MTLDataTypeFloat atIndex:1u];
    MTLFunctionDescriptor *typed = [MTLFunctionDescriptor new];
    typed.name = @"GPUPass";
    typed.specializedName = @"Xc";
    typed.constantValues = typed_values;
    error = nil;
    CHECK([library newFunctionWithDescriptor:typed error:&error] == nil);
    CHECK(error != nil);
    printf("descriptor_Xc checks=%d failures=%d\n", checks, failures);
    return failures != 0;
}
'''


def run(cmd: list[str | Path], *, env: dict[str, str], timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(part) for part in cmd], cwd=ROOT, env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)


def quartzcore_slice_and_wrapper() -> tuple[bytes, int]:
    raw = QUARTZCORE.read_bytes()
    candidates: list[bytes] = []
    cursor = 0
    while True:
        offset = raw.find(b"MTLB", cursor)
        if offset < 0:
            break
        cursor = offset + 4
        if offset + 0x20 > len(raw):
            continue
        size = struct.unpack_from("<Q", raw, offset + 0x10)[0]
        if 0x58 <= size <= len(raw) - offset:
            candidate = raw[offset:offset + size]
            if struct.unpack_from("<I", candidate, 0x18)[0] < len(candidate):
                candidates.append(candidate)
    for library in candidates:
        table_offset = struct.unpack_from("<Q", library, 0x18)[0]
        if table_offset + 4 > len(library):
            continue
        count = struct.unpack_from("<I", library, table_offset)[0]
        if count != 180:
            continue
        names: list[str] = []
        position = table_offset + 4
        for _ in range(count):
            if position + 4 > len(library):
                break
            record_size = struct.unpack_from("<I", library, position)[0]
            end = position + record_size
            if record_size < 4 or end > len(library):
                break
            name = None
            field = position + 4
            while field + 6 <= end:
                tag = library[field:field + 4]
                length = struct.unpack_from("<H", library, field + 4)[0]
                value = library[field + 6:field + 6 + length]
                if field + 6 + length > end:
                    break
                if tag == b"NAME":
                    name = value.split(bytes([0]), 1)[0].decode("ascii", errors="strict")
                field += 6 + length
            if name is None:
                break
            names.append(name)
            position = end
        if len(names) != 180 or "fixed_frag_lpf_cpf" not in names:
            continue

        wrappers: list[tuple[int, bytes]] = []
        scan = 0
        magic = bytes.fromhex("dec0170b")
        while True:
            start = library.find(magic, scan)
            if start < 0:
                break
            scan = start + 4
            if start + 20 > len(library):
                continue
            payload_off, payload_size = struct.unpack_from("<II", library, start + 8)
            span = payload_off + payload_size
            if payload_off < 20 or payload_size < 4 or span > len(library) - start:
                continue
            wrappers.append((start, library[start:start + span]))
            scan = start + span
        if len(wrappers) != 180:
            continue
        name_index = names.index("fixed_frag_lpf_cpf")
        wrapper_offset, wrapper = wrappers[name_index]
        if wrapper_offset != 311868 or len(wrapper) != 111032:
            raise RuntimeError(f"unexpected QuartzCore fixed fragment wrapper identity {wrapper_offset}/{len(wrapper)}")
        return wrapper, wrapper_offset
    raise RuntimeError("installed QuartzCore 180-wrapper MTLB slice or fixed_frag_lpf_cpf was unavailable")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    if not QUARTZCORE.is_file():
        print(f"test_track_g11_quartzcore_fixed_frag: unavailable: {QUARTZCORE}")
        return 2

    try:
        wrapper, wrapper_offset = quartzcore_slice_and_wrapper()
    except (OSError, RuntimeError, UnicodeError, struct.error) as exc:
        print(f"test_track_g11_quartzcore_fixed_frag: FAIL: {exc}")
        return 1

    source = (SRC / "NVMTLObjects.m").read_text(encoding="utf-8")
    for required in ("newFunctionWithDescriptor:(id)desc",
                     "nvmtl_compile_fragment_constants(spv, name",
                     ".byte_size = byte_size",
                     ".mtl_data_type = (uint32_t)type"):
        if required not in source:
            print(f"test_track_g11_quartzcore_fixed_frag: FAIL: missing specialization wiring {required!r}")
            return 1

    with tempfile.TemporaryDirectory(prefix="track-g11-") as directory:
        work = Path(directory)
        air_path = work / "fixed_frag_lpf_cpf.air"
        air_path.write_bytes(wrapper)
        c_path = work / "track_g11.c"
        c_path.write_text(HARNESS, encoding="utf-8")
        binary = work / "track_g11"
        sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("NVMTL_", "DYLD_"))}
        env["UBSAN_OPTIONS"] = "halt_on_error=1"
        if args.asan:
            env["ASAN_OPTIONS"] = "detect_leaks=0"
        compile_result = run(["xcrun", "clang", "-std=c11", "-arch", "x86_64", "-O1", "-g",
                              "-Wall", "-Wextra", "-Werror", *sanitizer,
                              "-I", SRC, c_path, SRC / "nvmtl_air_decode.c",
                              SRC / "nvmtl_air_gateway.c", SRC / "nvmtl_air_nir_fc_encode.c",
                              "-o", binary], env=env)
        if compile_result.returncode:
            print(compile_result.stdout)
            return compile_result.returncode
        result = run([binary, air_path], env=env)
        print(result.stdout, end="")
        if result.returncode:
            return result.returncode

        bundle = ROOT / "build/item328_native_standalone/NVMTLDriver.strict"
        compiler = ROOT / "build/item328_native_standalone/libnullarc_air_nir.dylib"
        if not bundle.is_file() or not compiler.is_file():
            print("test_track_g11_quartzcore_fixed_frag: missing strict bundle or Mesa compiler build")
            return 2
        descriptor_source = work / "descriptor.m"
        descriptor_source.write_text(DESCRIPTOR_HARNESS, encoding="utf-8")
        descriptor_binary = work / "descriptor"
        descriptor_result = run(["xcrun", "clang", "-arch", "x86_64", "-O1", "-g",
                                 *sanitizer, "-framework", "Foundation", "-framework", "Metal",
                                 descriptor_source, "-o", descriptor_binary], env=env)
        if descriptor_result.returncode:
            print(descriptor_result.stdout)
            return descriptor_result.returncode
        descriptor_env = dict(env)
        descriptor_env.update(NVMTL_AIR_STRICT="1", NVMTL_AIR_COMPILER_FC="1",
                              NVMTL_AIR_NIR_DYLIB=str(compiler),
                              NVMTL_AIRCACHE=str(work / "aircache"))
        descriptor_result = run([descriptor_binary, bundle,
                                 Path("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"),
                                 work], env=descriptor_env)
        print(descriptor_result.stdout, end="")
        if descriptor_result.returncode:
            return descriptor_result.returncode

    print(f"QUARTZCORE fixed_frag_lpf_cpf wrapper_offset={wrapper_offset} size={len(wrapper)}; full entry passes the scalable compositor fragment gateway guard")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
