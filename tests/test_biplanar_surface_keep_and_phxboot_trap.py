#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression tests for multi-plane IOSurface keep eviction and phxboot clean-shutdown SIGTERM handling."""

from pathlib import Path
import os
import signal
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[1]
KEEP_HDR = ROOT / "src/nmplugin/nvmtl_surface_keep.h"
NVMTL_DEV = ROOT / "src/nmplugin/NVMTLDevice.m"
PHXBOOT = ROOT / "tools/phxctl/phxboot.sh"


OBJC_HARNESS = r"""
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <assert.h>
#include "nvmtl_surface_keep.h"

static int g_dealloc_count = 0;

@interface MockKeepTex : NSObject {
@public
    IOSurfaceRef _surf;
    BOOL _surfOwned;
    NSUInteger _plane;
    uint64_t _surfKeepStamp;
    uint64_t _surfKeepUsed;
    uint64_t _surfKeepBytes;
    BOOL _hasSharedGrant;
}
@end

@implementation MockKeepTex
- (instancetype)initWithSurface:(IOSurfaceRef)surf plane:(NSUInteger)plane shared:(BOOL)shared {
    if ((self = [super init])) {
        _surf = surf;
        if (surf) {
            CFRetain(surf);
            _surfOwned = YES;
        }
        _plane = plane;
        _surfKeepBytes = surf ? (uint64_t)IOSurfaceGetAllocSize(surf) : 4096ull;
        _hasSharedGrant = shared;
    }
    return self;
}
- (void)dealloc {
    g_dealloc_count++;
    if (_surfOwned && _surf) {
        CFRelease(_surf);
        _surf = NULL;
    }
}
@end

static CFIndex mock_keep_internal_refs(NSDictionary *keep, IOSurfaceRef surf) {
    if (!keep || !surf) return 0;
    CFIndex n = 0;
    for (NSString *k in keep) {
        MockKeepTex *b = keep[k];
        if (b && b->_surf == surf && b->_surfOwned) n++;
    }
    return n;
}

static BOOL mock_keep_is_external(NSDictionary *keep, MockKeepTex *b) {
    if (!b || !b->_surf) return NO;
    const CFIndex rc = CFGetRetainCount(b->_surf);
    if (rc <= 1) return NO;
    const CFIndex internal = mock_keep_internal_refs(keep, b->_surf);
    return nvmtl_surface_keep_has_external_owner((long)rc, (long)internal) != 0;
}

static uint32_t mock_sweep_grace(NSMutableDictionary *keep, uint64_t now_ns, uint64_t grace_ns) {
    NSMutableArray *evict = nil;
    for (NSString *k in keep.allKeys) {
        MockKeepTex *b = keep[k];
        if (!b || !b->_surf) {
            if (!evict) evict = [NSMutableArray new];
            [evict addObject:k];
            continue;
        }
        const BOOL external = mock_keep_is_external(keep, b);
        if (nvmtl_surface_keep_observe(now_ns, grace_ns, &b->_surfKeepStamp, external) == NVMTL_SURF_KEEP_EVICT) {
            if (!evict) evict = [NSMutableArray new];
            [evict addObject:k];
        } else if (external) {
            b->_surfKeepUsed = now_ns;
        }
    }
    uint32_t n = (uint32_t)evict.count;
    for (NSString *k in evict) [keep removeObjectForKey:k];
    return n;
}

static uint32_t mock_reclaim_dead_shared(NSMutableDictionary *keep) {
    NSMutableArray *dropped = nil;
    NSMutableArray *evictKeys = nil;
    for (NSString *k in keep.allKeys) {
        MockKeepTex *b = keep[k];
        if (!b || !b->_hasSharedGrant) continue;
        if (!mock_keep_is_external(keep, b)) {
            if (!evictKeys) evictKeys = [NSMutableArray new];
            if (!dropped) dropped = [NSMutableArray new];
            [evictKeys addObject:k];
            [dropped addObject:b];
        }
    }
    uint32_t n = (uint32_t)evictKeys.count;
    for (NSString *k in evictKeys) [keep removeObjectForKey:k];
    [dropped removeAllObjects];
    return n;
}

static IOSurfaceRef create_nv12_surface(void) {
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @64,
        (id)kIOSurfacePlaneHeight: @64,
        (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @64,
        (id)kIOSurfacePlaneSize: @(64 * 64),
        (id)kIOSurfacePlaneOffset: @0,
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @32,
        (id)kIOSurfacePlaneHeight: @32,
        (id)kIOSurfacePlaneBytesPerElement: @2,
        (id)kIOSurfacePlaneBytesPerRow: @64,
        (id)kIOSurfacePlaneSize: @(64 * 32),
        (id)kIOSurfacePlaneOffset: @(64 * 64),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @64,
        (id)kIOSurfaceHeight: @64,
        (id)kIOSurfacePixelFormat: @((uint32_t)'420v'),
        (id)kIOSurfaceAllocSize: @(64 * 64 + 64 * 32),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

int main(void) {
    /* 1. Pure predicate boundary checks */
    assert(nvmtl_surface_keep_has_external_owner(1, 0) == 0);
    assert(nvmtl_surface_keep_has_external_owner(1, 1) == 0);
    assert(nvmtl_surface_keep_has_external_owner(2, 1) == 1);
    assert(nvmtl_surface_keep_has_external_owner(2, 2) == 0);
    assert(nvmtl_surface_keep_has_external_owner(3, 2) == 1);
    assert(nvmtl_surface_keep_has_external_owner(3, 3) == 0);

    /* 2. Real biplanar NV12 IOSurface grace eviction */
    @autoreleasepool {
        g_dealloc_count = 0;
        NSMutableDictionary *keep = [NSMutableDictionary new];
        IOSurfaceRef surf = create_nv12_surface();
        assert(surf != NULL);
        assert(IOSurfaceGetPlaneCount(surf) == 2);

        @autoreleasepool {
            MockKeepTex *y = [[MockKeepTex alloc] initWithSurface:surf plane:0 shared:NO];
            MockKeepTex *uv = [[MockKeepTex alloc] initWithSurface:surf plane:1 shared:NO];
            keep[@"p0"] = y;
            keep[@"p1"] = uv;
        }
        /* Caller + 2 planes => retain count 3 => externally owned */
        assert(CFGetRetainCount(surf) == 3);
        assert(mock_sweep_grace(keep, 1000ull, 500ull) == 0u);
        assert(keep.count == 2u);

        /* Caller drops external IOSurfaceRef => retain count settles at 2 (y + uv) */
        CFRelease(surf);
        surf = NULL;

        @autoreleasepool {
            /* First unreferenced observation stamps grace start without evicting */
            assert(mock_sweep_grace(keep, 2000ull, 500ull) == 0u);
            assert(keep.count == 2u);
            /* Still inside grace window */
            assert(mock_sweep_grace(keep, 2400ull, 500ull) == 0u);
            assert(keep.count == 2u);
            /* Grace elapsed: both planes break out of retainCount==2 cycle and deallocate */
            assert(mock_sweep_grace(keep, 2500ull, 500ull) == 2u);
            assert(keep.count == 0u);
        }
        assert(g_dealloc_count == 2);
    }

    /* 3. Biplanar dead-shared immediate reclamation vs active external pin */
    @autoreleasepool {
        g_dealloc_count = 0;
        NSMutableDictionary *keep = [NSMutableDictionary new];
        IOSurfaceRef liveSurf = create_nv12_surface();
        IOSurfaceRef deadSurf = create_nv12_surface();
        assert(liveSurf && deadSurf);

        @autoreleasepool {
            keep[@"live0"] = [[MockKeepTex alloc] initWithSurface:liveSurf plane:0 shared:YES];
            keep[@"live1"] = [[MockKeepTex alloc] initWithSurface:liveSurf plane:1 shared:YES];
            keep[@"dead0"] = [[MockKeepTex alloc] initWithSurface:deadSurf plane:0 shared:YES];
            keep[@"dead1"] = [[MockKeepTex alloc] initWithSurface:deadSurf plane:1 shared:YES];
        }
        CFRelease(deadSurf);
        deadSurf = NULL;

        @autoreleasepool {
            /* Only dead0 + dead1 (rc==2, internal==2) are reclaimed; live0 + live1 (rc==3) remain */
            assert(mock_reclaim_dead_shared(keep) == 2u);
        }
        assert(g_dealloc_count == 2);
        assert(keep.count == 2u);
        assert(keep[@"live0"] != nil && keep[@"live1"] != nil);

        CFRelease(liveSurf);
        liveSurf = NULL;
        @autoreleasepool {
            assert(mock_reclaim_dead_shared(keep) == 2u);
        }
        assert(g_dealloc_count == 4);
        assert(keep.count == 0u);
    }
    return 0;
}
"""


class BiplanarSurfaceKeepAndPhxbootTrapTests(unittest.TestCase):
    def test_nvmtl_device_uses_multi_entry_external_owner_check(self):
        src = NVMTL_DEV.read_text(encoding="utf-8")
        self.assertIn("nvmtl_surface_keep_internal_refs", src)
        self.assertIn("nvmtl_surface_keep_is_external", src)
        self.assertNotIn("CFGetRetainCount(b->_surf) > 1", src)
        self.assertNotIn("CFGetRetainCount(b->_surf) <= 1", src)

    def test_compiled_biplanar_iosurface_keep_asan_ubsan(self):
        with tempfile.TemporaryDirectory(prefix="biplanar-keep-") as td:
            td_path = Path(td)
            src_m = td_path / "harness.m"
            bin_out = td_path / "harness"
            src_m.write_text(OBJC_HARNESS, encoding="utf-8")
            cmd = [
                "xcrun", "clang", "-fobjc-arc",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(KEEP_HDR.parent),
                "-framework", "Foundation",
                "-framework", "IOSurface",
                str(src_m), "-o", str(bin_out),
            ]
            subprocess.run(cmd, check=True, timeout=30)
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
            subprocess.run([str(bin_out)], check=True, env=env, timeout=15)

    def _stage_phxboot_sandbox(self, tmp: Path, *, iop_ok: int = 42, slow_watch: bool = True):
        gpu = tmp / "gpu"
        cmds = tmp / "bin"
        dr = tmp / "DiagnosticReports"
        pg = tmp / "PhxGPU"
        (pg / "NVMTLDriver.bundle/Contents/MacOS").mkdir(parents=True, exist_ok=True)
        (pg / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").write_text("drv", encoding="utf-8")
        (gpu / "backup").mkdir(parents=True, exist_ok=True)
        subprocess.run(["/usr/bin/tar", "-C", str(tmp), "-czf", str(gpu / "backup/PhxGPU.tgz"), "PhxGPU"], check=True)
        (gpu / "phxctl").mkdir(parents=True, exist_ok=True)
        dr.mkdir(parents=True, exist_ok=True)
        cmds.mkdir(parents=True, exist_ok=True)
        (gpu / "phxboot-m2").write_text("", encoding="utf-8")
        for rel in ("full.sh", "phxctl/mesboot"):
            p = gpu / rel
            p.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
            p.chmod(0o755)

        events = tmp / "events.log"
        events.write_text("", encoding="utf-8")
        stub = cmds / "stub"
        stub.write_text(
            f"""#!/bin/bash
echo "$*" >> "{events}"
case "$1" in
    ioreg)
        case "$*" in
            *' -l') echo '  "phx-build" = 36' ;;
            *-rc\\ PhxAMDFB\\ -d2*) exit 0 ;;
            *-rc\\ PhxAMDFB*) echo "+-o PhxAMDFB <class PhxAMDFB, id 1, registered, matched, active>" ;;
            *-rc\\ NMXAccel*) echo "+-o NMXAccel <class NMXAccel, id 2, registered, matched, active>" ;;
            *-rc\\ IOFramebuffer*) echo "+-o PhxAMDFB <class PhxAMDFB, id 1, registered, matched, active>" ;;
        esac
        ;;
    sysctl)
        case "$*" in
            *-n\\ debug.nvaccel_iop_ok*) echo "{iop_ok}" ;;
            *-n\\ debug.phxfb_zc_faults*) echo "0" ;;
            *-n\\ debug.phxagdc*) echo "1" ;;
            *-n*) echo "0" ;;
        esac
        ;;
    pgrep) exit 0 ;;
    ls) exit 0 ;;
    sleep)
        if [ "{1 if slow_watch else 0}" = "1" ] && [ "${{2:-0}}" = "5" ]; then
            if [ -f "{tmp}/hold_in_watch" ]; then
                exec /bin/sleep 30
            fi
        fi
        exit 0
        ;;
esac
exit 0
""",
            encoding="utf-8",
        )
        stub.chmod(0o755)
        for name in ("ioreg", "sysctl", "nvram", "shutdown", "sync", "pgrep", "ls", "sleep"):
            w = cmds / name
            w.write_text(f'#!/bin/bash\nexec "{stub}" "{name}" "$@"\n', encoding="utf-8")
            w.chmod(0o755)

        mark = tmp / "phxboot.pending"
        log = tmp / "phxboot.log"
        allow = tmp / "nvmtl-allow.txt"
        script = tmp / "phxboot.sh"
        text = (
            PHXBOOT.read_text(encoding="utf-8")
            .replace("G=/Users/Shared/gpu;", f"G={gpu};")
            .replace("LOG=/var/log/phxboot.log;", f"LOG={log};")
            .replace("MARK=/var/db/phxboot.pending;", f"MARK={mark};")
            .replace("ALLOW=/Library/GPUBundles/nvmtl-allow.txt;", f"ALLOW={allow};")
            .replace("DR=/Library/Logs/DiagnosticReports", f"DR={dr}")
            .replace("PG=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU;", f"PG={pg};")
        )
        script.write_text(text, encoding="utf-8")
        script.chmod(0o755)
        env = dict(os.environ, PATH=f"{cmds}:/usr/bin:/bin")
        return script, env, gpu, mark, log, events

    def test_clean_sigterm_during_watch_clears_pending_and_rearms_healthy_m2(self):
        with tempfile.TemporaryDirectory(prefix="phxboot-sigterm-") as td:
            tmp = Path(td)
            script, env, gpu, mark, log, events = self._stage_phxboot_sandbox(tmp, iop_ok=64, slow_watch=True)
            # Let t=0..20 pass instantly so M2_HEALTHY=1 is set, then hold in t=20..90 watch
            proc = subprocess.Popen(["/bin/bash", str(script)], env=env)
            try:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    if mark.exists() and log.exists() and "enabling DCN 3.1.4 zero-copy" in log.read_text(encoding="utf-8"):
                        (tmp / "hold_in_watch").write_text("1", encoding="utf-8")
                        time.sleep(0.15)
                        break
                    time.sleep(0.01)
                self.assertTrue(mark.exists(), "pending marker must be active during startup watch")
                proc.send_signal(signal.SIGTERM)
                rc = proc.wait(timeout=4.0)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()

            self.assertEqual(rc, 0)
            self.assertFalse(mark.exists(), "clean SIGTERM must remove phxboot.pending")
            self.assertFalse((gpu / "phxboot-off").exists(), "clean SIGTERM must never trip phxboot-off")
            ev = events.read_text(encoding="utf-8")
            self.assertIn("nvram phxfb-boot=1", ev, "healthy M2 watch must re-arm consumed one-shot phxfb-boot=1")

            # Subsequent boot must run cleanly without seeing a leftover pending marker
            (tmp / "hold_in_watch").unlink(missing_ok=True)
            script2, env2, _, mark2, log2, _ = self._stage_phxboot_sandbox(tmp, iop_ok=64, slow_watch=False)
            proc2 = subprocess.Popen(["/bin/bash", str(script2)], env=env2)
            try:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    if log2.exists() and "\ndone " in log2.read_text(encoding="utf-8"):
                        break
                    time.sleep(0.05)
                proc2.terminate()
                proc2.wait(timeout=3.0)
            finally:
                if proc2.poll() is None:
                    proc2.kill()
                    proc2.wait()
            self.assertFalse((gpu / "phxboot-off").exists())
            self.assertFalse(mark2.exists())
            self.assertNotIn("previous attempt did not finish", log2.read_text(encoding="utf-8"))

    def test_early_sigterm_before_healthy_frames_clears_pending_without_rearming_nvram(self):
        with tempfile.TemporaryDirectory(prefix="phxboot-early-term-") as td:
            tmp = Path(td)
            (tmp / "hold_in_watch").write_text("1", encoding="utf-8")
            script, env, gpu, mark, log, events = self._stage_phxboot_sandbox(tmp, iop_ok=0, slow_watch=True)
            proc = subprocess.Popen(["/bin/bash", str(script)], env=env)
            try:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    if mark.exists() and log.exists() and "armed and released" in log.read_text(encoding="utf-8"):
                        time.sleep(0.1)
                        break
                    time.sleep(0.02)
                self.assertTrue(mark.exists())
                proc.send_signal(signal.SIGTERM)
                rc = proc.wait(timeout=4.0)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()

            self.assertEqual(rc, 0)
            self.assertFalse(mark.exists(), "early SIGTERM must still clear phxboot.pending")
            self.assertFalse((gpu / "phxboot-off").exists())
            self.assertNotIn("nvram phxfb-boot=1", events.read_text(encoding="utf-8"),
                             "unproven M2 (iop_ok=0) must fail closed and not re-arm phxfb-boot=1")

    def test_hard_hang_sigkill_preserves_pending_marker_and_trips_failsafe_next_boot(self):
        with tempfile.TemporaryDirectory(prefix="phxboot-sigkill-") as td:
            tmp = Path(td)
            (tmp / "hold_in_watch").write_text("1", encoding="utf-8")
            script, env, gpu, mark, log, _ = self._stage_phxboot_sandbox(tmp, iop_ok=64, slow_watch=True)
            proc = subprocess.Popen(["/bin/bash", str(script)], env=env)
            try:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    if mark.exists() and log.exists() and "armed and released" in log.read_text(encoding="utf-8"):
                        break
                    time.sleep(0.02)
                self.assertTrue(mark.exists())
                proc.kill()
                proc.wait(timeout=4.0)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()

            self.assertTrue(mark.exists(), "hard hang / SIGKILL must leave phxboot.pending on disk")
            # Next boot sees leftover marker and engages phxboot-off fail-safe
            (tmp / "hold_in_watch").unlink(missing_ok=True)
            subprocess.run(["/bin/bash", str(script)], env=env, check=True, timeout=10)
            self.assertTrue((gpu / "phxboot-off").exists(), "next boot after hard hang must create phxboot-off")
            self.assertFalse(mark.exists())


if __name__ == "__main__":
    unittest.main()
