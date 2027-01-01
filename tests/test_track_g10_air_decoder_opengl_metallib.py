#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only regression for function-local AIR metadata and system library admission."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"
OPENGL = Path("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/Resources/default.metallib")
CORE_DISPLAY = Path("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib")

PROBE = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <unistd.h>
#include "item327_air_fixture.h"
#include "nvmtl_air_loader_strict.h"

static nvmtl_air_sem_module_t mod;

enum fixture_case {
    VALID_METADATA, DANGLING_DISTINCT, BAD_DISTINCT_SELF, ORDINARY_FORWARD,
    BAD_TYPE, BAD_VALUE, WIDE_NON_TBAA, POOL_LIMIT, RECORD_LIMIT, CFG_LIMIT,
    CFG_EXTENDED, CFG_EXT_LIMIT, PHI_BAD_BLOCK, CAST_PREDICATE, CAST_BAD_WIDTH, CAST_BAD_VALUE
};

static void emit_local_strings(bw_t *w)
{
    /* METADATA_STRINGS abbreviation with two VBR6 operands and a blob. */
    bw_put(w, 2u, 3u);
    bw_vbr(w, 4u, 5u);
    bw_put(w, 1u, 1u);
    bw_vbr(w, 35u, 8u);
    for (unsigned i = 0; i < 2u; ++i) {
        bw_put(w, 0u, 1u);
        bw_put(w, 2u, 3u);
        bw_vbr(w, 6u, 5u);
    }
    bw_put(w, 0u, 1u);
    bw_put(w, 5u, 3u);

    bw_put(w, 4u, 3u);
    bw_vbr(w, 1u, 6u);
    bw_vbr(w, 4u, 6u);
    bw_vbr(w, 5u, 6u);
    bw_align32(w);
    bw_put(w, 1u, 32u);
    bw_put(w, 'T', 8u);
    bw_align32(w);
}

static unsigned make_fixture(bw_t *w, enum fixture_case variant)
{
    spec_t s;
    make_item327_ps_interp(&s, "metadata_test");
    const uint32_t i64 = (uint32_t)ty_i64(&s);
    const unsigned first_offset_value = (unsigned)s.nmconst + 1u;
    for (unsigned field = 0; field < 9u; ++field)
        mconst_int(&s, i64, 4u * field);
    const uint32_t i1 = (uint32_t)ty_add(&s, (ty_t){.kind = TK_INT, .bits = 1u});
    const uint32_t i8 = (uint32_t)ty_add(&s, (ty_t){.kind = TK_INT, .bits = 8u});
    mconst_int(&s, i1, 0);

    bw_init(w);
    bw_raw_magic(w);
    blk_t module = bw_begin(w, 2u, 8u, 2u);
    bw_rec(w, 2u, 1u, (uint64_t[]){2u}, 1u);
    bw_rec_chars(w, 2u, 2u, s.triple);
    emit_type_block(w, &s);
    emit_function_record(w, &s);
    emit_const_block(w, &s, s.mconst, s.nmconst);
    emit_metadata_block(w, &s);

    blk_t function = bw_begin(w, 2u, 12u, 2u);
    uint64_t block_count = 1u;
    if (variant == CFG_LIMIT) block_count = NVMTL_AIR_SEM_MAX_BLOCKS + 1u;
    if (variant == CFG_EXTENDED || variant == PHI_BAD_BLOCK) block_count = NVMTL_AIR_SEM_MAX_EXT_BLOCKS;
    if (variant == CFG_EXT_LIMIT) block_count = NVMTL_AIR_SEM_MAX_EXT_BLOCKS + 1u;
    bw_rec(w, 2u, 1u, &block_count, 1u);
    blk_t metadata = bw_begin(w, 2u, 15u, 3u);
    emit_local_strings(w);
    const unsigned name = (unsigned)s.nmd - 2u + 1u; /* excludes NAME/NAMED_NODE */
    const unsigned distinct = name + 1u;
    const unsigned scalar = distinct + 1u;
    const unsigned first_offset = scalar + 1u;
    const unsigned wide = first_offset + 9u;
    const uint64_t self = variant == BAD_DISTINCT_SELF ? name : distinct;
    const uint64_t target = variant == DANGLING_DISTINCT ? wide + 1u : scalar;
    bw_rec(w, 3u, 5u, (uint64_t[]){self, target}, 2u);
    const uint64_t scalar_parent = variant == ORDINARY_FORWARD ? wide : name;
    bw_rec(w, 3u, 3u, &scalar_parent, 1u);

    for (unsigned field = 0; field < 9u; ++field) {
        const uint64_t type = variant == BAD_TYPE ? UINT32_MAX : i64;
        const uint64_t value = variant == BAD_VALUE ? UINT32_MAX : first_offset_value + field;
        bw_rec(w, 3u, 2u, (uint64_t[]){type, value}, 2u);
    }
    uint64_t fields[NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS + 1u] = { name };
    for (unsigned field = 0; field < 9u; ++field) {
        fields[1u + field * 2u] = scalar;
        fields[2u + field * 2u] = first_offset + field;
    }
    if (variant == WIDE_NON_TBAA) fields[1] = name;
    const unsigned count = variant == RECORD_LIMIT ? NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS + 1u : 19u;
    const unsigned repeats = variant == POOL_LIMIT ? NVMTL_AIR_SEM_MAX_MD_NODE_POOL / 3u + 1u : 1u;
    for (unsigned i = 0; i < repeats; ++i) bw_rec(w, 3u, 3u, fields, count);
    bw_end(w, metadata);
    for (uint64_t label = 1u; label < block_count; ++label)
        bw_rec(w, 2u, 11u, &label, 1u);
    if (variant == CFG_EXTENDED || variant == PHI_BAD_BLOCK) {
        const uint32_t arg_type = s.types[s.fn_ty].ret;
        uint64_t predecessor = block_count - 2u;
        if (variant == PHI_BAD_BLOCK) predecessor += UINT64_C(1) << 32u;
        bw_rec(w, 2u, 16u, (uint64_t[]){arg_type, 2u, predecessor}, 3u);
    }
    const int cast = variant >= CAST_PREDICATE;
    if (cast) {
        const uint64_t source = variant == CAST_BAD_VALUE ? UINT64_MAX : 2u;
        const uint64_t dest = variant == CAST_BAD_WIDTH ? i1 : i8;
        bw_rec(w, 2u, 3u, (uint64_t[]){source, dest, NVMTL_AIR_SEM_CAST_ZEXT}, 3u);
    }
    bw_rec(w, 2u, 10u, (uint64_t[]){cast ? 2u : 1u}, 1u);
    bw_end(w, function);
    bw_end(w, module);
    emit_strtab_block(w, s.name);
    return wide - 1u;
}

static void check_fixture(enum fixture_case variant, int status, unsigned block)
{
    bw_t w;
    const unsigned wide = make_fixture(&w, variant);
    const size_t bytes = w.bit / 8u;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    uint32_t flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    if (variant >= CFG_EXTENDED)
        flags |= NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO;
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, bytes, flags, &info, &mod, &err), status);
    if (status != NVMTL_AIR_DECODE_OK) {
        CHECK_EQ(err.status, status);
        CHECK_EQ(err.block_id, block);
        CHECK_EQ(mod.md_count, 0u);
        return;
    }
    CHECK_EQ(mod.md_count, wide + 1u);
    CHECK_EQ(mod.metadata[wide - 11u].operands[1], wide - 10u);
    CHECK_EQ(mod.metadata[wide].operand_count, 19u);
    CHECK_EQ(mod.md_node_operand_pool_count, 3u);
    CHECK_EQ(mod.md_node_operand_pool[2], wide - 1u);
    char out[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len = 0;
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, out, sizeof out, &text_len, &err), NVMTL_AIR_DECODE_OK);
    CHECK(text_len && strstr(out, "@metadata_test("));
    if (variant == CFG_EXTENDED) {
        CHECK_EQ(mod.functions[0].block_count, NVMTL_AIR_SEM_MAX_EXT_BLOCKS);
        CHECK_HAS(out, "br label %bb27");
        CHECK_HAS(out, "phi <4 x float> [ %0, %bb26 ]");
    }
    if (variant == CAST_PREDICATE) CHECK_HAS(out, "zext i1 false to i8");

    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, 3u, flags, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_TRUNCATED);
    w.buf[0] = 0u;
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, bytes, flags, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_BAD_MAGIC);
}

enum vertex_case { VALID_VERTEX, BAD_VERTEX_ADDRESS_SPACE, BAD_VERTEX_LOAD };

static void make_readonly_vertex(fixture_t *fixture, enum vertex_case variant)
{
    spec_t s = {0};
    s.name = "readonly_vertex";
    s.triple = kItem327Triple;
    s.emit_metadata = s.emit_function = 1;
    const uint32_t i32 = (uint32_t)ty_i32(&s);
    const uint32_t i64 = (uint32_t)ty_i64(&s);
    const uint32_t f32 = (uint32_t)ty_f32(&s);
    const uint32_t vec = (uint32_t)ty_vec(&s, f32, 4u);
    const uint32_t ptr = (uint32_t)ty_ptr(&s, 2u);
    s.fn_ty = ty_func(&s, vec, (uint32_t[]){ptr, i32}, 2u);

    mconst_int(&s, i32, 0);
    mconst_int(&s, i32, 1);
    mconst_int(&s, i32, 2);
    mconst_int(&s, i32, 16);
    const int32_t zero = md_val(&s, i32, 1u);
    const int32_t one = md_val(&s, i32, 2u);
    const int32_t two = md_val(&s, i32, 3u);
    const int32_t size = md_val(&s, i32, 4u);
    const int32_t type_name = md_str(&s, "air.arg_type_name");
    const int32_t float4 = md_str(&s, "float4");
    const int32_t arg_name = md_str(&s, "air.arg_name");
    const int32_t buffer = md_node(&s, (int32_t[]){
        zero, md_str(&s, "air.buffer"), md_str(&s, "air.location_index"), zero, one,
        md_str(&s, "air.read"), md_str(&s, "air.address_space"),
        variant == BAD_VERTEX_ADDRESS_SPACE ? one : two,
        md_str(&s, "air.arg_type_size"), size, md_str(&s, "air.arg_type_align_size"), size,
        type_name, float4, arg_name, md_str(&s, "positions")
    }, 16u);
    const int32_t vid = md_node(&s, (int32_t[]){
        one, md_str(&s, "air.vertex_id"), type_name, md_str(&s, "uint"), arg_name, md_str(&s, "vid")
    }, 6u);
    const int32_t position = md_node(&s, (int32_t[]){md_str(&s, "air.position"), type_name, float4}, 3u);
    const int32_t inputs = md_node(&s, (int32_t[]){buffer, vid}, 2u);
    const int32_t outputs = md_node(&s, &position, 1u);
    const int32_t fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    const int32_t entry = md_node(&s, (int32_t[]){fn, outputs, inputs}, 3u);
    s.md[md_next(&s)] = (md_t){.kind = MDK_NAME, .str = "air.vertex"};
    s.md[md_next(&s)] = (md_t){.kind = MDK_NAMED, .ops = {entry}, .nops = 1u};

    s.insts[0] = (in_t){.code = 3u, .ops = {1u, i64, NVMTL_AIR_SEM_CAST_ZEXT}, .nops = 3u};
    s.insts[1] = (in_t){.code = 43u, .ops = {1u, vec, 3u, 1u}, .nops = 4u};
    const uint32_t alignment = variant == BAD_VERTEX_LOAD ? 4u : 5u;
    s.insts[2] = (in_t){.code = 20u, .ops = {1u, vec, alignment, 0u}, .nops = 4u};
    s.ninst = 3;
    s.ret_kind = 2;
    s.ret_rel = 1u;
    build_fixture(&s, fixture);
}

static unsigned spawn_calls;
static int block_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attr, char *const args[], char *const env[])
{
    (void)pid; (void)path; (void)actions; (void)attr; (void)args; (void)env;
    ++spawn_calls;
    return EPERM;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } spawn_hooks[] = {
    {(const void *)block_spawn, (const void *)posix_spawn},
    {(const void *)block_spawn, (const void *)posix_spawnp},
};

typedef int (*strict_decode_fn)(const uint8_t *, size_t, const char *, uint32_t,
                                nvmtl_air_strict_result_t *);
typedef void (*strict_free_fn)(nvmtl_air_strict_result_t *);

static void check_readonly_vertex(strict_decode_fn decode, strict_free_fn release, const char *cache,
                                  enum vertex_case variant, uint32_t reason)
{
    fixture_t fixture;
    make_readonly_vertex(&fixture, variant);
    nvmtl_air_strict_result_t cold;
    const int status = decode(fixture.data, fixture.size, cache, NVMTL_AIR_GATEWAY_OPTIONS_V1, &cold);
    CHECK_EQ(cold.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    if (variant == VALID_VERTEX) {
        CHECK_EQ(status, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cold.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        if (status == NVMTL_AIR_GATEWAY_OK) {
            nvmtl_air_strict_result_t warm;
            CHECK_EQ(decode(fixture.data, fixture.size, cache, NVMTL_AIR_GATEWAY_OPTIONS_V1, &warm),
                     NVMTL_AIR_GATEWAY_OK);
            CHECK_EQ(warm.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
            CHECK_EQ(warm.gw.text_len, cold.gw.text_len);
            CHECK(warm.gw.text && cold.gw.text && warm.gw.text_len == cold.gw.text_len &&
                  memcmp(warm.gw.text, cold.gw.text, cold.gw.text_len) == 0);
            release(&warm);
        }
    } else {
        CHECK_EQ(status, NVMTL_AIR_GATEWAY_ERR_GUARD);
        CHECK_EQ(cold.diag.guard_reason, reason);
        CHECK_EQ(cold.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED);
        CHECK(cold.gw.text == NULL && cold.gw.text_len == 0u);
    }
    release(&cold);
}

static void check_library(strict_decode_fn decode, strict_free_fn release,
                          id<MTLDevice> device, const char *path, const char *cache,
                          const char *label, unsigned expected_wrappers,
                          BOOL require_all)
{
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    NSData *lib = [NSData dataWithContentsOfURL:url];
    if (!lib) {
        printf("%s unavailable\n", label);
        CHECK(NO);
        return;
    }
    NSMutableSet<NSString *> *entries = [NSMutableSet set];
    unsigned wrappers = 0, accepted = 0, canonical_text = 0;
    const uint8_t *bytes = lib.bytes;
    for (size_t offset = 0; offset + 20u <= lib.length; ++offset) {
        if (memcmp(bytes + offset, "\xde\xc0\x17\x0b", 4u) != 0) continue;
        uint32_t start, size;
        memcpy(&start, bytes + offset + 8u, sizeof start);
        memcpy(&size, bytes + offset + 12u, sizeof size);
        const size_t span = (size_t)start + size;
        if (start < 20u || size < 4u || span > lib.length - offset) continue;
        ++wrappers;
        const BOOL readonly_vertex = expected_wrappers == 47u && wrappers >= 19u && wrappers <= 21u;
        nvmtl_air_strict_result_t result;
        const int status = decode(bytes + offset, span, readonly_vertex ? cache : NULL,
                                  NVMTL_AIR_GATEWAY_OPTIONS_V1, &result);
        printf("%s wrapper=%u offset=%zu status=%d decode=%d block=%u record=%u guard=%u\n",
               label, wrappers, offset, status, result.diag.decode_status,
               result.diag.decode_block_id, result.diag.decode_record_code, result.diag.guard_reason);
        if (status == NVMTL_AIR_GATEWAY_OK) {
            NSString *name = [NSString stringWithUTF8String:result.gw.entry_name];
            CHECK(name.length && result.gw.text_len);
            if (name.length) [entries addObject:name];
            ++accepted;
            if (readonly_vertex) {
                nvmtl_air_strict_result_t warm;
                CHECK_EQ(result.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
                CHECK_EQ(result.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
                CHECK_EQ(decode(bytes + offset, span, cache, NVMTL_AIR_GATEWAY_OPTIONS_V1, &warm),
                         NVMTL_AIR_GATEWAY_OK);
                CHECK_EQ(warm.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
                CHECK(warm.gw.text && result.gw.text && warm.gw.text_len == result.gw.text_len &&
                      memcmp(warm.gw.text, result.gw.text, result.gw.text_len) == 0);
                release(&warm);
            }
        }
        if (expected_wrappers == 47u) {
            nvmtl_air_decode_info_t info;
            nvmtl_air_decode_error_t err;
            const uint32_t flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                   NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
                                   NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI;
            int rc = nvmtl_air_decode_semantic_ex(bytes + offset, span, flags, &info, &mod, &err);
            if (rc == NVMTL_AIR_DECODE_OK) {
                char text[NVMTL_AIR_SEM_MAX_TEXT];
                size_t text_len = 0;
                rc = nvmtl_air_decode_to_text(&mod, text, sizeof text, &text_len, &err);
                if (rc == NVMTL_AIR_DECODE_OK && text_len) ++canonical_text;
            }
            if (readonly_vertex) {
                CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
                CHECK_EQ(status, NVMTL_AIR_GATEWAY_OK);
            }
            if (wrappers == 4u || wrappers == 5u || wrappers == 6u || wrappers == 8u || wrappers == 11u)
                CHECK(rc == NVMTL_AIR_DECODE_OK || err.block_id == 12u);
        }
        release(&result);
        offset += span - 1u;
    }
    CHECK_EQ(wrappers, expected_wrappers);
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
    CHECK(library != nil && error == nil);
    CHECK([entries isEqualToSet:[NSSet setWithArray:library.functionNames ?: @[]]]);
    if (require_all) CHECK_EQ(accepted, expected_wrappers);
    printf("%s wrappers=%u accepted=%u rejected=%u library=%s entries=%lu extended_text=%u\n",
           label, wrappers, accepted, wrappers - accepted, library ? "yes" : "no",
           (unsigned long)entries.count, canonical_text);
}

int main(int argc, char **argv)
{
    if (argc != 5) return 2;
    check_fixture(VALID_METADATA, NVMTL_AIR_DECODE_OK, 0u);
    check_fixture(DANGLING_DISTINCT, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u);
    check_fixture(BAD_DISTINCT_SELF, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u);
    check_fixture(ORDINARY_FORWARD, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u);
    check_fixture(BAD_TYPE, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u);
    check_fixture(BAD_VALUE, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u);
    check_fixture(WIDE_NON_TBAA, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u);
    check_fixture(POOL_LIMIT, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u);
    check_fixture(RECORD_LIMIT, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u);
    check_fixture(CFG_LIMIT, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u);
    check_fixture(CFG_EXTENDED, NVMTL_AIR_DECODE_OK, 0u);
    check_fixture(CFG_EXT_LIMIT, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u);
    check_fixture(PHI_BAD_BLOCK, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u);
    check_fixture(CAST_PREDICATE, NVMTL_AIR_DECODE_OK, 0u);
    check_fixture(CAST_BAD_WIDTH, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u);
    check_fixture(CAST_BAD_VALUE, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u);

    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!bundle) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    strict_decode_fn decode = dlsym(bundle, "nvmtl_air_strict_air_to_text");
    strict_free_fn release = dlsym(bundle, "nvmtl_air_strict_result_free");
    const char *cache = getenv("NVMTL_AIRCACHE");
    if (!decode || !release || !cache) return 1;
    Class cls = NSClassFromString(@"NVMTLDevice");
    if (!cls) return 1;
    @autoreleasepool {
        /* Keep the alloc-only device alive until process exit. This avoids
         * both the live device initializer and the superclass deallocator. */
        id<MTLDevice> device = [cls alloc];
        check_readonly_vertex(decode, release, cache, VALID_VERTEX, NVMTL_AIR_GATEWAY_GUARD_OK);
        check_readonly_vertex(decode, release, cache, BAD_VERTEX_ADDRESS_SPACE, NVMTL_AIR_GATEWAY_GUARD_METADATA);
        check_readonly_vertex(decode, release, cache, BAD_VERTEX_LOAD, NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION);
        check_library(decode, release, device, argv[2], cache, "OpenGL", 47u, argv[4][0] == '1');
        check_library(decode, release, device, argv[3], NULL, "CoreDisplay", 4u, YES);
        unsigned forbidden = 0;
        for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
            const char *name = _dyld_get_image_name(i);
            if (name && (strcasestr(name, "libvulkan") || strcasestr(name, "turnip") ||
                         strcasestr(name, "radv") || strcasestr(name, "metal2vulkan") ||
                         (strcasestr(name, "libllvm") && !strstr(name, "/libllvm-flatbuffers.dylib"))))
                ++forbidden;
        }
        CHECK_EQ(forbidden, 0u);
        CHECK_EQ(spawn_calls, 0u);
        printf("checks=%d failures=%d forbidden_images=%u spawn=%u\n",
               g_checks, g_failures, forbidden, spawn_calls);
        fflush(stdout);
        _Exit(g_failures != 0);
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true", help="instrument the direct decoder and test harness")
    parser.add_argument("--require-opengl", action="store_true", help="require strict admission of all 47 OpenGL wrappers")
    parser.add_argument("--bundle", type=Path,
                        default=ROOT / "build/item328_native_standalone/NVMTLDriver.strict")
    args = parser.parse_args()
    bundle = args.bundle.resolve(strict=True)
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NVMTL_", "DYLD_"))}
    env.update(NVMTL_AIR_STRICT="1", UBSAN_OPTIONS="halt_on_error=1")
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    with tempfile.TemporaryDirectory(prefix="track-g10-") as directory:
        work = Path(directory)
        source = work / "probe.m"
        binary = work / "probe"
        source.write_text(PROBE, encoding="utf-8")
        cache = work / "aircache"
        cache.mkdir()
        env["NVMTL_AIRCACHE"] = str(cache)
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        *sanitizer, "-I", SRC, "-I", ROOT / "tests", source,
                        SRC / "nvmtl_air_decode.c", "-framework", "Foundation",
                        "-framework", "Metal", "-o", binary], check=True, env=env, timeout=180)
        subprocess.run([binary, bundle, OPENGL, CORE_DISPLAY, str(int(args.require_opengl))],
                       check=True, env=env, timeout=120)


if __name__ == "__main__":
    main()
