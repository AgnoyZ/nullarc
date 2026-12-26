#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 308 offline review + deterministic CPU mock lifetime/order tests for no-copy buffer ownership.

Scope (strictly CPU-only; no Metal device, Vulkan object, GPU probe, live state read/write or network):
  1. Static source contract for the no-copy fallback wrapper/storage lifetime review:
       - newBufferWithBytesNoCopy captures the caller's original bytes/length for the deallocator,
         clears `_hostDealloc` before a nil return (NullArc nil-return ownership policy/inference; Apple's
         makeBuffer(bytesNoCopy:...) page documents nil on failure without an explicit nil-callback
         guarantee), and keeps the copied-fallback `_hostPtr`/`_hostLen` sync contract unchanged;
       - -[NVMTLBuffer dealloc] captures those deallocator arguments before nvmtl_vk_buffer_retire
         zeroes _b/_shadow, retires GPU backings first, then calls the caller deallocator once with
         the original pointer and length;
       - NVMTLEventSync copyInputs is cached at seal/submit, sync_in runs before submit and sync_out
         runs after GPU completion but before part/resource release; command completion releases
         parts/resources only after the GPU wait and completion callbacks follow AdvancePart.
  2. An Objective-C CPU mock harness compiling the *extracted shipped code*:
       - production -[NVMTLDevice(Contract) newBufferWithBytesNoCopy:...] from NVMTLDevice_contract.m;
       - production -[NVMTLBuffer dealloc] and nvmtl_buffer_sync_in/out from NVMTLObjects*.m;
       - production nvmtl_submission_copies / nvmtl_prepare_submission_copies from NVMTLEventSync.m;
     against deterministic host-memory doubles with ASan/UBSan and event-order recording.
     It pins zero/private/memoryless refusal, NULL-pointer stand-in, failed allocation (no deallocator
     call), imported Shared, managed VRAM-copy and refusal fallback, copied fallback lifetime through
     sync_in/writeback/release ordering, copyInputs writtenOnly selection, managed sync_out branch and
     guarded sync helpers.

Item 307 fault causality is NOT claimed: no process image or live repro is used here.  The tests
demonstrate the ownership contract defects in the shipped deallocator path (premature deallocator call
and NULL/length-0 deallocator arguments after retire) without speculating about the faulting build.
"""
from __future__ import annotations

import glob
import os
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests/buffer_lifetime"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def objects_impl_rel() -> str:
    """Resolve the large NVMTLObjects implementation TU without hard-coding its basename."""
    matches = sorted((ROOT / "src/nmplugin").glob("NVMTLObjects*.m"))
    if len(matches) != 1:
        raise AssertionError(f"expected one NVMTLObjects*.m implementation, found {len(matches)}")
    return matches[0].relative_to(ROOT).as_posix()


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def last_function_body(text: str, signature: str) -> str:
    start = text.rindex(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def static_contract() -> None:
    contract = read("src/nmplugin/NVMTLDevice_contract.m")
    objs_h = read("src/nmplugin/NVMTLObjects.h")
    objs_rel = objects_impl_rel()
    objs = read(objs_rel)
    events = read("src/nmplugin/NVMTLEventSync.m")

    method = function_body(
        contract,
        "- (id)newBufferWithBytesNoCopy:(void *)a0 length:(NSUInteger)a1 "
        "options:(NSUInteger)a2 deallocator:(id)a3",
    )
    assert "b->_hostBytes = a0; b->_hostBytesLen = (size_t)a1;" in method, \
        "no-copy construction must capture the caller bytes/length for the deallocator"
    assert "z->_hostBytes = NULL; z->_hostBytesLen = (size_t)n;" in method, \
        "NULL-pointer stand-in must capture its (NULL,length) deallocator arguments"
    fail_at = method.index("if (nvmtl_vk_buffer_create(a1, 1, &b->_b) || !b->_b.map)")
    assert "b->_hostDealloc = nil;" in method[fail_at:], \
        "failed no-copy creation must clear the deallocator under NullArc's nil-return ownership policy/inference"
    assert method.index("b->_hostDealloc = nil;", fail_at) < method.index("return nil;", fail_at), \
        "deallocator must be cleared before returning nil"
    assert "b->_hostPtr = a0; b->_hostLen = (size_t)a1;" in method, \
        "copied fallback sync contract (_hostPtr/_hostLen) must remain intact"

    dealloc_at = objs.index("@implementation NVMTLBuffer\n")
    dealloc = function_body(objs[dealloc_at:], "- (void)dealloc {")
    assert "void *const hostBytes = _hostBytes;" in dealloc, \
        "dealloc must capture the original bytes before retiring backings"
    assert "const size_t hostBytesLen = _hostBytesLen;" in dealloc, \
        "dealloc must capture the original length before retiring backings"
    assert dealloc.index("hostBytes = _hostBytes") < dealloc.index("nvmtl_vk_buffer_retire(&_b)"), \
        "deallocator arguments must be captured before nvmtl_vk_buffer_retire zeroes _b"
    assert "d(hostBytes, (NSUInteger)hostBytesLen);" in dealloc, \
        "deallocator must receive the captured original bytes/length"
    assert "d(_hostPtr ?: _b.map" not in dealloc, \
        "deallocator must not read retired/zeroed _b/_hostPtr fields"
    assert "void *_hostBytes; size_t _hostBytesLen;" in objs_h, \
        "NVMTLBuffer must carry the captured deallocator bytes/length"

    copies = function_body(
        events,
        "static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly)",
    )
    assert "if (!buffer || (!buffer->_hostPtr && !buffer->_shadow.map)) continue;" in copies, \
        "copyInputs must include only host-copy and managed-shadow backings"
    assert "if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&" in copies, \
        "writeback must preserve the written-only texture filter"
    prep = function_body(events, "static void nvmtl_prepare_submission_copies(NVMTLSubmissionPart *part)")
    assert "if (part->copyInputsPrepared) return;" in prep, "copyInputs must be cached per sealed part"
    assert "part->copyInputsPrepared = YES;" in prep, "copyInputs preparation must be marked complete"

    advance = function_body(events, "- (BOOL)nvmtlAdvancePart {")
    sync_in_at = advance.index("for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);")
    assert sync_in_at < advance.index("nvmtl_vk_inflight_new();") < advance.index("nvmtl_vk_submit_begin("), \
        "sync_in must happen after copyInputs preparation and before the submission"
    sync_out_at = advance.index("for (NVMTLBuffer *buffer in nvmtl_submission_copies(part->resources, YES)) "
                                "nvmtl_buffer_sync_out(buffer);")
    assert sync_out_at < advance.index("_parts[_nextPart++] = [NSNull null];"), \
        "sync_out must happen after GPU completion and before the part is released"
    finish = function_body(events, "- (void)nvmtlFinishExecution:(NSError *)error {")
    assert finish.index("nvmtl_cb_finalize") < finish.index("nvmtl_gsub_finish") < \
        finish.index("[_parts removeAllObjects];"), \
        "remaining GPU work must be drained before parts/resources are released"
    assert finish.index("_executionDone = YES;") < finish.index("[_parts removeAllObjects];"), \
        "completion state transitions before parts/resources are released"
    assert finish.index("[_parts removeAllObjects];") < finish.index("[(NVMTLResSet *)_resources removeAllObjects];"), \
        "parts must be released before the command buffer's resource set"
    sync = last_function_body(objs, "static void nvmtl_buffer_sync_in(NVMTLBuffer *b)")
    assert "if (!b || !b->_hostPtr || !b->_b.map || !b->_hostLen) return;" in sync, \
        "sync_in must keep its null backing guard"
    sync_out = last_function_body(objs, "static void nvmtl_buffer_sync_out(NVMTLBuffer *b)")
    assert "if (b && b->_shadow.map) {" in sync_out and \
        "if (!b || !b->_hostPtr || !b->_b.map || !b->_hostLen) return;" in sync_out, \
        "sync_out must preserve managed-shadow and copy-fallback branches"


def build_mock_harness() -> None:
    contract = read("src/nmplugin/NVMTLDevice_contract.m")
    objs_rel = objects_impl_rel()
    objs = read(objs_rel)
    events = read("src/nmplugin/NVMTLEventSync.m")

    contract_method = function_body(
        contract,
        "- (id)newBufferWithBytesNoCopy:(void *)a0 length:(NSUInteger)a1 "
        "options:(NSUInteger)a2 deallocator:(id)a3",
    )
    dealloc_at = objs.index("@implementation NVMTLBuffer\n")
    dealloc = function_body(objs[dealloc_at:], "- (void)dealloc {")
    sync_in = last_function_body(objs, "static void nvmtl_buffer_sync_in(NVMTLBuffer *b)")
    sync_out = last_function_body(objs, "static void nvmtl_buffer_sync_out(NVMTLBuffer *b)")
    copies = function_body(
        events,
        "static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly)",
    )
    prep = function_body(events, "static void nvmtl_prepare_submission_copies(NVMTLSubmissionPart *part)")

    fixtures = read("tests/buffer_lifetime_fixtures.m")
    # Insert the production dealloc into the NVMTLBuffer implementation so it sees the class's ivars.
    impl_at = fixtures.index("@implementation NVMTLBuffer\n")
    impl_end = fixtures.index("\n@end", impl_at)
    fixtures = fixtures[:impl_end] + "\n" + dealloc + fixtures[impl_end:]

    cases = read("tests/buffer_lifetime_cases.m")
    source = fixtures + "\n"
    source += sync_in + "\n"
    source += sync_out + "\n"
    source += copies + "\n"
    source += prep + "\n"
    source += "@implementation NVMTLDevice (ProductionContract)\n" + contract_method + "\n@end\n"
    source += cases

    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "production.m"
    generated.write_text(source)
    binary = BUILD / "test"
    command = shlex.split(os.environ.get("OBJC", "clang")) + [
        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer",
        "-I" + str(ROOT / "src/nmplugin"),
        str(generated), "-framework", "Foundation", "-framework", "Metal", "-o", str(binary),
    ]
    comp = subprocess.run(command, text=True, capture_output=True)
    if comp.returncode != 0:
        sys.stderr.write(comp.stdout + comp.stderr)
        raise SystemExit(comp.returncode)
    env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
    res = subprocess.run([str(binary)], timeout=90, env=env, text=True, capture_output=True)
    sys.stdout.write(res.stdout)
    if res.returncode != 0:
        sys.stderr.write(res.stderr)
        raise SystemExit(res.returncode)


def main() -> int:
    static_contract()
    print("test_item308_buffer_lifetime: static ownership/lifetime contract OK")
    build_mock_harness()
    print("test_item308_buffer_lifetime: OK (CPU-only mock lifetime/order cases; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
