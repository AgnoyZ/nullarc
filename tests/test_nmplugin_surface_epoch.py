#!/usr/bin/env python3
"""CPU-only regression for the NVMTLDevice.m registration-epoch surface backing cache.

The extraction pattern is the same one tests/test_nmplugin_surface_key.py uses: the production functions are cut
out of the real source and compiled against minimal Objective-C/IOSurface doubles, so the cache gate, the
selector-23 seeding condition and the lazy backing upgrade under test are the shipped code, not a copy.

What it pins (offline; no GPU, Vulkan, Metal or IOSurface object is created):
  * a cached backing made before the share gate opened (no selector-23 binding, _ssGeneration == 0) is retired
    exactly once whenever the registration epoch advances;
  * the retired entry leaves both the weak cache and the strong pin dictionary, so nothing is leaked;
  * a fresh backing created in the new epoch is re-bound once and seeds _ssGeneration, which is the condition
    NVMTLEventSync.m checks before it records a frame target;
  * an unchanged epoch retires nothing, and the retirement runs before every cache lookup in
    nvmtlNewSurfaceTexture;
  * the LAZY epoch upgrade (nvmtl_surface_ensure_shared) re-binds a long-lived pre-grant root in place once per
    epoch: seeds _ssGeneration, bumps _iGen, retires the old image/buffer until root dealloc, and re-registers
    the root in the device caches;
  * calling ensure_shared again in the same epoch is a fast no-op;
  * a failed import (or owns == 0) rolls back cleanly with _ssGeneration == 0 and the original backing intact;
  * a view whose _viewGen lags the root's _iGen is rebuilt once against the new image (and its stale handles are
    retired), without UAF.
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests/surface_epoch"


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def line_with(text, prefix):
    for line in text.splitlines():
        if line.startswith(prefix):
            return line
    raise AssertionError("production source lost %r" % prefix)


def static_contract(device, events):
    method = function(device, "- (id<MTLTexture>)nvmtlNewSurfaceTexture:")
    sync_at = method.index("nvmtl_surface_cache_epoch_sync(self, cache);")
    lookup_at = method.index("[cache objectForKey:key]")
    assert sync_at < lookup_at, "the epoch cache gate must run before the backing lookup"
    assert "if (surf) nvmtl_surface_cache_epoch_sync(self, cache);" in method, "gate must be surface-only"
    keys = line_with(device, "static char nvmtl_surface_cache_key,")
    for name in ("nvmtl_surface_cache_key", "nvmtl_surface_keep_key", "nvmtl_surface_epoch_key"):
        assert name in keys, "production source lost the %s associated-object key" % name
    assert "nvmtl_surf_share_bind_surface(surf, t);" in function(device, "static int nvmtl_surface_image_create("), \
        "the host/family import path must still bind before it caches"
    mark = function(events, "static void nvmtl_ss_mark_generation(")
    assert "!r->_ssGeneration" in mark, "a backing without a generation must not be recorded as a target"
    assert "nvmtl_surface_ensure_shared(t);" in mark, \
        "the lazy epoch upgrade must run before the generation snapshot in nvmtl_ss_mark_generation"
    seal = function(events, "- (void)nvmtlSealPartWithSignal:")
    assert "!r->_ssGeneration" in seal, "sealing must still drop a surface with no selector-23 generation"
    # A no-share-target row must name the exact backing the seal-time filter judged: the IOSurface id plus the
    # _surf/_vramOn/_hostOn/_plane/_ssGeneration fields, so a pre-grant backing (generation 0) is distinguishable
    # from a surface that was never imported. These are diagnostic fields only; the filter above is unchanged.
    evidence = function(events, "static void nvmtl_ws_submit_evidence(")
    fields = "surface=%u _surf=%u _vramOn=%u _hostOn=%u _plane=%lu _ssGeneration=%u"
    assert fields in evidence, "submit-evidence row lost the backing diagnostic fields"
    assert '"no-share-target"' in evidence, "submit-evidence lost the no-share-target outcome name"
    # The lazy upgrade: before any handle read, once per epoch, rollback keeps the original backing.
    ensure = function(device, "void nvmtl_surface_ensure_shared(NVMTLTexture *t)")
    assert "@synchronized (r)" in ensure, "the upgrade must hold the root monitor"
    assert "r->_ssBindEpoch = ep;" in ensure, "a successful re-upgrade must record the epoch"
    assert "nvmtl_surface_grant_live(r)" in ensure, \
        "the fast path must confirm the wrapped grant is still the live binding"
    assert "r->_ssAttemptEpoch == curEpoch" in ensure, \
        "a failed epoch must not be retried in a tight loop"
    assert "r->_ssGeneration = 0;" in ensure, \
        "a failed re-upgrade must roll the generation back for no-share-target"
    assert "r->_ssBindEpoch = prevEpoch;" in ensure, \
        "a failed attempt must preserve the last SUCCESSFUL bind epoch"
    grant_live = function(device, "static int nvmtl_surface_grant_live(NVMTLTexture *r)")
    assert "nvmtl_surf_share_grant(" in grant_live, \
        "the live-binding check must ask the selector-23 grant seam"
    assert "sharedGrant" in grant_live, "the live binding must match the exact wrapped grant identity"
    assert "_ssAttemptEpoch" in (ROOT / "src/nmplugin/NVMTLObjects.h").read_text(), \
        "the failed-attempt epoch field must exist"
    upgrade = function(device, "static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r)")
    assert "phx_surface_export_span" in upgrade, "the upgrade must apply the ONE span rule"
    assert "nvmtl_surf_share_bind_surface(surf, r);" in upgrade, "the upgrade must bind before importing"
    assert "nvmtl_surf_share_import_host(ssid, base, span, nvmtl_host_import_cb, &hb, &grant, &owns)" in upgrade, \
        "the upgrade must use the nomination/claim host-import seam"
    assert "if (r->_ssGeneration == 0) return;" in upgrade, "a failed bind must stop cleanly"
    assert "r->_ssGeneration = 0;" in upgrade, "a failed import must roll the generation back"
    assert "nvmtl_vk_image_create_buffer_alias" in upgrade, "the upgrade reuses the alias-image seam"
    assert "_retiredBackings" in upgrade, "the replaced backing must be retired, not freed"


def objects_contract(objects):
    dirty = function(objects, "static void nvmtl_surf_dirty(NVMTLCommandBuffer *cb, NVMTLTexture *t)")
    assert "nvmtl_surface_ensure_shared(t);" in dirty, \
        "nvmtl_surf_dirty must attempt the lazy upgrade before the generation snapshot"
    nvview = function(objects, "- (void *)nvview {")
    assert nvview.startswith("- (void *)nvview {\n    nvmtl_surface_ensure_shared(self);"), \
        "nvview must run the lazy upgrade before any handle is read or built"
    sample = function(objects, "- (void *)nvsampleview {")
    assert sample.startswith("- (void *)nvsampleview { nvmtl_surface_ensure_shared(self);"), \
        "nvsampleview must run the lazy upgrade before sampling handles are read"
    # NVMTLTexture's dealloc is the second -dealloc in the file; the first belongs to NVMTLResSet.
    tex_dealloc_at = objects.index("@implementation NVMTLTexture")
    dealloc = function(objects[tex_dealloc_at:], "- (void)dealloc {")
    assert "_retiredBackings" in dealloc, "root dealloc must release the retired backings (zero UAF, zero leak)"
    vwf = function(objects, "- (id<MTLTexture>)nvmtlViewWithFormat:(MTLPixelFormat)f levels:(NSRange)levels {")
    assert "_viewGen = " in vwf, "a new view must start in sync with the root's image generation"
    vwf2 = function(objects, "- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:(MTLTextureType)tt")
    assert "_viewGen = " in vwf2, "the typed view creator must also start in sync"
    assert "@interface NVMTLRetiredBacking" in (ROOT / "src/nmplugin/NVMTLObjects.h").read_text(), \
        "the retired-backing carrier must exist"


def main():
    device = (ROOT / "src/nmplugin/NVMTLDevice.m").read_text()
    events = (ROOT / "src/nmplugin/NVMTLEventSync.m").read_text()
    objects = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()
    static_contract(device, events)
    objects_contract(objects)

    fixtures = (ROOT / "tests/surface_epoch_fixtures.m").read_text()
    cases = (ROOT / "tests/surface_epoch_cases.m").read_text()
    source = fixtures + "\n"
    source += function(device, "static void nvmtl_surface_cache_epoch_sync(") + "\n"
    source += function(device, "static void nvmtl_surf_share_bind_surface(") + "\n"
    source += function(device, "static int nvmtl_host_import_cb(") + "\n"
    source += function(device, "static uint64_t nvmtl_surface_keep_size(") + "\n"
    source += function(device, "static void nvmtl_surface_view_resync_locked(") + "\n"
    source += function(device, "static void nvmtl_surface_upgrade_root_locked(") + "\n"
    source += function(device, "static int nvmtl_surface_grant_live(") + "\n"
    source += function(device, "void nvmtl_surface_ensure_shared(NVMTLTexture *t)") + "\n"
    source += cases

    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "production.m"
    generated.write_text(source)
    binary = BUILD / "test"
    command = shlex.split(os.environ.get("OBJC", "clang")) + [
        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer",
        "-I" + str(ROOT / "src/nmplugin"), "-I" + str(ROOT / "src/uapi"),
        str(generated), "-framework", "Foundation", "-o", str(binary),
    ]
    subprocess.run(command, check=True)
    # LeakSanitizer is not supported on this macOS platform and aborts at startup; leak-freedom is pinned by the
    # dealloc cases (g_alive == 0) plus the ASan allocator's quarantine catching any UAF instead.
    env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
    subprocess.run([str(binary)], check=True, timeout=60, env=env)
    print("test_nmplugin_surface_epoch: OK")


if __name__ == "__main__":
    sys.exit(main())
