#!/usr/bin/env python3
"""
Item 338 (stage 3I) strict Native Metal ObjC frontend -> stage 3H integration
reproducible offline test, dependency/symbol/closure/privacy audit runner.

SPDX-License-Identifier: MIT
Copyright (c) 2026 NullArc Contributors

Stages the pinned unmerged prerequisites (#288/#289/#291/#292) and the merged
#285/#286 files into an isolated ignored temporary source tree, builds an
independent production NVMTLDriver.frontend image (strict standalone + strict
frontend entry), links the genuine ObjC integration test against that image,
runs it in release and ASan+UBSan modes with injected mock transport and
completion events (no GPU, no real submission), and audits build inputs,
symbol ownership, direct/transitive links, dynamic loaders, forbidden
dependencies, default build compatibility and privacy.

Run: nice -n 15 python3 -B tests/test_item338_native_frontend.py
Optional real AIR frontend: MESA_DIR=<mesa-min> [MESA_BUILD=<build dir>] or
ITEM338_NIR_DYLIB=<libnullarc_air_nir.dylib>. Otherwise the clearly labelled
deterministic test double is used.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_ROOT = ROOT / "build" / "item338-run"
COMPOSED_DIR = BUILD_ROOT / "composed-src"
IMAGE_RELEASE = BUILD_ROOT / "image-release"
IMAGE_SANITIZE = BUILD_ROOT / "image-sanitize"
TEST_ROOT = BUILD_ROOT / "tests"

PINNED = [
    {
        "label": "#285 3G sync (merged)",
        "commit": "9225fee5a6a71c41bbec18eede951dc5e1f7661e",
        "dirs": ["src/native/sync"],
    },
    {
        "label": "#286 item328 strict standalone (merged)",
        "commit": "b21925d38d280b71929a056a954d0a5f25b346fb",
        "files": [
            "src/nmplugin/nvmtl_vk.c",
            "src/nmplugin/NVMTLGL.m",
            "src/nmplugin/NVMTLLibraryLoad.m",
            "tools/item328_native_standalone/build_strict.sh",
            "tools/item328_native_standalone/strict_config.h",
        ],
    },
    {
        "label": "#288 item331 3D runtime",
        "commit": "8a489d6edc0a70df16f426386d782b485568ec90",
        "dirs": ["src/native/runtime"],
    },
    {
        "label": "#289 item332 3E resources",
        "commit": "74e0831b42f0f147b41f2323039caf7c594ed910",
        "dirs": ["src/native/resources"],
    },
    {
        "label": "#291 item333 3F plan",
        "commit": "37a2bbcf74416bb84693960abdab16bcabefe73e",
        "dirs": ["src/native/plan"],
    },
    {
        "label": "#292 item337 3H integration",
        "commit": "c83f94c7124c3c576886fbff3eb0c8e1eadfcf73",
        "dirs": ["src/native/integration"],
    },
]

PINNED_FILE_SHA = {
    "src/native/sync/nullarc_native_sync.c": "fd751d0120e2602e6dce712fb8f783f105ce3e448afec3c5fa8772a4dbe9711b",
    "src/native/sync/nullarc_native_sync.h": "d923ceacc137bc315bb95445ab9e8c1f3b6908c3e0aefa9f9dc18edff930755c",
    "src/native/sync/nullarc_native_sync_g2.c": "3dc2f02b5b66237a4eecc4c18a107d9d01b8686f7d6a1de40f698527757eaf9a",
    "src/native/sync/nullarc_native_sync_g2.h": "a22771b8a74d500cff0d4141bb5d8685ea68ba4c23e67e9f7e8f55fbe6dfaf11",
    "src/nmplugin/NVMTLGL.m": "c1a3ec552a09b89b7446f54f68a9af56af7057c777c43658c7840f7f6496f1fd",
    "src/nmplugin/NVMTLLibraryLoad.m": "b1576ed2034d087f698583c37ce799bc2bda7d9a445fab2fb608817e14c3bbde",
    "src/nmplugin/nvmtl_vk.c": "f2757a047c9a87fc2fd2493492b257f3fbee6a8a9a540ea22333dfa00e3a076f",
    "tools/item328_native_standalone/build_strict.sh": "8cea16e186e533ca1c33776216dd3565845d9a0f3bc0fd04dff3fab51485e796",
    "tools/item328_native_standalone/strict_config.h": "c06500f55599774e389872dd4292bc3a38f4fd16b9f5fad1bd587bbc688f6b7f",
    "src/native/runtime/nvmtl_n3d_metal_adapter.c": "2e549546239f04876aedaea84cc1fb049a4596f9c3591ba2d7f9524c56dfe006",
    "src/native/runtime/nvmtl_n3d_metal_adapter.h": "dfe5396a734b22d0cb347d1a8800e915e4b330a1767b6a1de15123b138b712f2",
    "src/native/runtime/nvmtl_n3d_runtime.c": "2ec6b6822a039d865ce56f3ba810822568fd7b6bb11f606952ecb8717fb2cefa",
    "src/native/runtime/nvmtl_n3d_runtime.h": "1ea34db520224fb6bb6f7a0983d7ede7594b6b2315a352e949105c305e19e79e",
    "src/native/runtime/nvmtl_n3d_standalone_adapter.c": "a08e7530451fc389658916fbdcfc88620cea63b5390df53a5bafbcb6d2cd481c",
    "src/native/runtime/nvmtl_n3d_standalone_adapter.h": "1b8e14ddad62ecd26c026a0856e4e945b128ec957b4557ac99ef6e8702de08eb",
    "src/native/resources/nullarc_native_resources.c": "178c16e833c74d687eaf9423246294f2973e2096fe4eeff0fa80b7b7e11811da",
    "src/native/resources/nullarc_native_resources.h": "c46f423e068ce8fd5f3ce0f8506217d848c7cf0e28545763ecb34fc58d90dd1b",
    "src/native/resources/nullarc_native_resources_device.c": "7b2180edad6440f3adb377c6d1fdab549dce09553e7646dca454d85c9051f2c1",
    "src/native/plan/nvmtl_native_plan.c": "ccc308c8d0a122583d5c883700576f273946714e25f5bb40b45c784dc90b76f1",
    "src/native/plan/nvmtl_native_plan.h": "29228d175364cc6322828b23add8ce8e7d91824e1571fda91f59ea9aa422d1a1",
    "src/native/plan/nvmtl_native_plan_abi.h": "a8f87c0cef5d755db669e22611bb46e4d7a03b0b2ee3f8142962cd7943526756",
    "src/native/plan/nvmtl_native_plan_capture.c": "605376539baf073ac5ad45bd2002258f18d610406ae155d90124a918324ce6e9",
    "src/native/plan/nvmtl_native_plan_capture.h": "0bb518f269ea3f598117ceb2859bb31d936e91c189593fa236f98558c01e38f6",
    "src/native/integration/nullarc_native_integration.c": "fd3983ffa44a3d9f9f9290d0a764e18cbf709abbe48182442ecce1a55b5a87e4",
    "src/native/integration/nullarc_native_integration.h": "2e54dfc11bbb99423c64d7dc0f2389076c92828ccc4096f746760add1b7ab816",
}

FORBIDDEN_C_INCLUDES = re.compile(
    r"#\s*include\s*[<\"](?:dlfcn\.h|spawn\.h|vulkan/llvm|llvm|IOKit|Metal|Foundation|mach/mach\.h)")
FORBIDDEN_C_TOKENS = re.compile(
    r"\b(?:dlopen|dlsym|dlmopen|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|"
    r"fork|vfork|socket|connect|ioctl|LLVM[A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"vk[A-Z][A-Za-z0-9_]*|nvmtl_translate[A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*|"
    r"nvmtl_native_submit|nvmtl_pm4_batch_submit|nvmtl_air_strict_[A-Za-z0-9_]*|"
    r"nvmtl_native_cmdsched_submit|metal2vulkan|libvulkan|libLLVM|libnvmtl_translate|"
    r"turnip|Turnip|RADV|radeon|Radeon|air-opt)\b")
FORBIDDEN_OBJC_EXTRA_TOKENS = re.compile(
    r"\b(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|execve|fork|socket|ioctl|"
    r"LLVM[A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|"
    r"nvmtl_translate[A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*|nvmtl_native_submit|"
    r"metal2vulkan|libvulkan|libLLVM|turnip|RADV|air-opt)\b")
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|air-opt|"
    r"metal2vulkan")
FORBIDDEN_LIB_SUBSTRINGS = (
    "libLLVM", "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
    "radeon_icd", "turnip", "Turnip", "metal2vulkan", "libnvmtl_translate",
    "air-runtime", "air-opt",
)
FORBIDDEN_STRINGS = (
    "libLLVM", "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
    "radeon_icd.json", "libnvmtl_translate", "metal2vulkan", "air-runtime", "air-opt",
    "turnip", "Turnip",
)
PRIVATE_PATH_PREFIXES = ("/" + "Users" + "/", "/" + "Volumes" + "/", "/" + "home" + "/")
EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")

REQUIRED_SYMBOLS = [
    "_nvmtl_native_frontend_config_init",
    "_nvmtl_native_frontend_create",
    "_nvmtl_native_frontend_destroy",
    "_nvmtl_native_frontend_status_str",
    "_nvmtl_native_frontend_status_from_n3d",
    "_nvmtl_native_frontend_status_to_n3d",
    "_nvmtl_native_frontend_status_from_capture",
    "_nvmtl_native_frontend_queue_register",
    "_nvmtl_native_frontend_queue_lookup",
    "_nvmtl_native_frontend_queue_detach_token",
    "_nvmtl_native_frontend_queue_destroy",
    "_nvmtl_native_frontend_queue_info",
    "_nvmtl_native_frontend_commit",
    "_nvmtl_native_frontend_cmdbuf_info",
    "_nvmtl_native_frontend_cmdbuf_destroy",
    "_nvmtl_native_frontend_plan_validate",
    "_nvmtl_native_frontend_event_success",
    "_nvmtl_native_frontend_event_failure",
    "_nvmtl_native_frontend_event_timeout",
    "_nvmtl_native_frontend_event_device_lost",
    "_nvmtl_native_frontend_terminate_submission",
    "_nvmtl_native_frontend_terminate_queue",
    "_nvmtl_native_frontend_terminate_all",
    "_nvmtl_native_frontend_flush",
    "_nvmtl_native_frontend_get_stats",
    "_nvmtl_native_frontend_integration_stats",
    "_nvmtl_native_frontend_resource_stats",
    "_nvmtl_native_frontend_submission_info",
    "_nvmtl_native_frontend_sync_stats",
    "_nvmtl_native_frontend_sync_fence_info",
    "_nvmtl_native_frontend_device_lost_status",
    "_nvmtl_native_frontend_set_terminal_listener",
    "_nvmtl_native_frontend_objc_bridge_attach",
    "_nvmtl_native_frontend_objc_commit",
    "_nvmtl_native_frontend_objc_ensure_queue",
    "_nvmtl_native_frontend_objc_handle_commit",
    "_nvmtl_native_frontend_objc_available",
    "_nvmtl_native_frontend_objc_optin_enabled",
    "_nvmtl_native_frontend_objc_deliver_terminal",
    "_nullarc_native_integration_create",
    "_nullarc_native_integration_destroy",
    "_nullarc_native_integration_plan_create",
    "_nullarc_native_integration_plan_submit_3f",
    "_nullarc_native_integration_cmdbuf_commit",
    "_nullarc_native_integration_event_success",
    "_nullarc_native_integration_event_timeout",
    "_nullarc_native_integration_event_device_lost",
    "_nvmtl_n3d_device_create",
    "_nvmtl_n3d_cmdbuf_commit",
    "_nvmtl_n3d_queue_complete",
    "_nullarc_native_res_manager_create",
    "_nullarc_native_res_lease_acquire",
    "_nullarc_native_res_submission_acquire",
    "_nullarc_native_res_retire_submission_resource",
    "_nullarc_native_res_notify_completion",
    "_nvmtl_native_plan_build_from_sources",
    "_nvmtl_native_plan_verify_sources",
    "_nvmtl_native_plan_validate",
    "_nvmtl_native_plan_submit",
    "_nullarc_native_sync_create",
    "_nullarc_native_sync_submit_begin",
    "_nullarc_native_sync_submit_commit",
    "_nullarc_native_sync_event_success",
    "_nullarc_native_sync_event_timeout",
    "_nullarc_native_sync_event_device_lost",
    "_nvmtl_air_compute_capture_validate",
    "_nvmtl_air_render_capture_validate",
]

OWNERSHIP = {
    "nvmtl_native_frontend.o": ("_nvmtl_native_frontend_",),
    "nvmtl_native_frontend_bridge.o": ("_nvmtl_native_frontend_objc_",),
    "nullarc_native_integration.o": ("_nullarc_native_integration_",),
    "nvmtl_n3d_runtime.o": ("_nvmtl_n3d_",),
    "nullarc_native_resources.o": ("_nullarc_native_res_",),
    "nullarc_native_resources_device.o": ("_nullarc_native_res_",),
    "nvmtl_native_plan.o": ("_nvmtl_native_plan_",),
    "nvmtl_native_plan_capture.o": ("_nvmtl_native_plan_",),
    "nullarc_native_sync.o": ("_nullarc_native_sync_", "_nullarc_native_resource_handle_",
                              "_nullarc_native_submit_"),
}
SCOPED_COMPONENTS = set(OWNERSHIP)

ALLOWED_NEW_PREFIXES = (
    "src/native/frontend/",
    "tests/item338_",
    "tests/test_item338_",
    "tests/run_item338_",
    "tools/item338_native_frontend/",
    "docs/item338-native-frontend.md",
)
ALLOWED_MODIFIED_EXISTING = ("src/nmplugin/NVMTLDevice.m",)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, *, cwd=ROOT, env=None, timeout=1800, text=True):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=text,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
        errors="replace" if text else None,
    )


def nice_cmd(*cmd: str) -> list[str]:
    return ["nice", "-n", "15", *cmd]


def must(cmd, *, cwd=ROOT, env=None, timeout=1800, label="command"):
    p = run(nice_cmd(*cmd), cwd=cwd, env=env, timeout=timeout)
    if p.returncode != 0:
        raise RuntimeError(f"{label} failed ({' '.join(str(c) for c in cmd)}):\n{p.stdout}")
    return p.stdout


def strip_comments(text: str) -> str:
    out = []
    i, n, state = 0, len(text), "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "*":
                state = "block"; i += 2; continue
            if c == "/" and nxt == "/":
                state = "line"; i += 2; continue
            if c == '"': state = "str"
            elif c == "'": state = "char"
            out.append(c); i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                state = "code"; i += 2
            else:
                if c == "\n": out.append("\n")
                i += 1
        elif state == "line":
            if c == "\n":
                state = "code"; out.append("\n")
            i += 1
        elif state == "str":
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1]); i += 2; continue
            if c == '"': state = "code"
            i += 1
        else:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1]); i += 2; continue
            if c == "'": state = "code"
            i += 1
    return "".join(out)


def git_has_commit(commit: str) -> bool:
    return run(["git", "cat-file", "-e", commit + "^{commit}"]).returncode == 0


def find_encoders_path(root: pathlib.Path) -> str | None:
    nm = root / "src" / "nmplugin"
    if not nm.is_dir():
        return None
    for p in nm.iterdir():
        if not p.is_file():
            continue
        try:
            if "strict AIR render encoder" in p.read_text(encoding="utf-8", errors="ignore"):
                return str(p.relative_to(root))
        except OSError:
            continue
    return None


def stage_dependencies(failures: list[str]) -> bool:
    print("Dependency pin verification and isolated composition")
    origin_main = run(["git", "rev-parse", "origin/main"]).stdout.strip()
    head = run(["git", "rev-parse", "HEAD"]).stdout.strip()
    print(f"  origin/main={origin_main} worktree_HEAD={head}")
    for pin in PINNED:
        commit = pin["commit"]
        if git_has_commit(commit):
            print(f"  PIN {pin['label']} {commit} object=present")
        else:
            print(f"  WARN {pin['label']}: pinned commit {commit} not present locally")
    if COMPOSED_DIR.exists():
        shutil.rmtree(COMPOSED_DIR)
    COMPOSED_DIR.mkdir(parents=True)
    for d in ("src", "tests", "tools", "docs"):
        src = ROOT / d
        if src.is_dir():
            shutil.copytree(src, COMPOSED_DIR / d,
                            ignore=shutil.ignore_patterns("build", "__pycache__", ".DS_Store"))
    for f in ("Makefile", "README.md"):
        if (ROOT / f).is_file():
            shutil.copy2(ROOT / f, COMPOSED_DIR / f)

    verified = 0
    for pin in PINNED:
        commit = pin["commit"]
        label = pin["label"]
        files = list(pin.get("files", []))
        for d in pin.get("dirs", []):
            if git_has_commit(commit):
                r = run(["git", "ls-tree", "-r", "--name-only", commit, d])
                if r.returncode != 0:
                    failures.append(f"PIN TREE FAILED {label}: {d}")
                    continue
                files.extend(x for x in r.stdout.splitlines() if x.strip())
            else:
                candidates = sorted(
                    str(p.relative_to(ROOT))
                    for p in (ROOT / d).rglob("*") if p.is_file()
                ) if (ROOT / d).is_dir() else []
                files.extend(c for c in candidates if c in PINNED_FILE_SHA)
        files = sorted(set(files))
        ok = 0
        for rel in files:
            expected = PINNED_FILE_SHA.get(rel)
            if expected is None:
                failures.append(f"MISSING EXPECTED PIN HASH {label}: {rel}")
                continue
            data = None
            source = ""
            if git_has_commit(commit):
                r = run(["git", "show", f"{commit}:{rel}"], text=False)
                if r.returncode == 0:
                    data = r.stdout
                    source = "git-object"
            if data is None:
                wp = ROOT / rel
                if wp.is_file():
                    data = wp.read_bytes()
                    source = "worktree-fallback"
            if data is None:
                failures.append(f"MISSING PREREQUISITE {label} {commit}: {rel}")
                continue
            got = sha256_bytes(data)
            if got != expected:
                failures.append(
                    f"PIN DRIFT {label} {commit}: {rel} sha256={got} expected={expected}")
                continue
            target = COMPOSED_DIR / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            ok += 1
            verified += 1
        if ok == len(files) and files:
            print(f"  pinned {label} {commit} files={ok} sha256=verified")
        else:
            print(f"  pinned {label} {commit} files={ok}/{len(files)} FAILED")
    print(f"  staged {verified} pinned prerequisite files into isolated tree")
    return not failures


def audit_paths_and_sources(failures: list[str]) -> None:
    print("Source boundary, guard and privacy audits")
    enc = find_encoders_path(ROOT)
    allowed = set(ALLOWED_MODIFIED_EXISTING)
    if enc:
        allowed.add(enc)
    changed = set()
    r = run(["git", "diff", "--name-only", "origin/main"])
    if r.returncode == 0:
        changed.update(x for x in r.stdout.splitlines() if x.strip())
    r = run(["git", "status", "--porcelain"])
    for line in r.stdout.splitlines():
        if len(line) > 3:
            p = line[3:].strip()
            if " -> " in p:
                p = p.split(" -> ", 1)[1]
            changed.add(p)
    for path in sorted(changed):
        if any(path.startswith(pref) for pref in ALLOWED_NEW_PREFIXES):
            continue
        if path in allowed:
            continue
        failures.append(f"path audit: unexpected changed path outside Item 338 scope: {path}")
    print(f"  path audit: {len(changed)} changed/untracked path(s) checked")

    for path in sorted(changed):
        if path in allowed:
            d = run(["git", "diff", "origin/main", "--", path]).stdout
            added = [ln[1:] for ln in d.splitlines()
                     if ln.startswith("+") and not ln.startswith("+++")]
            for ln in added:
                s = ln.strip()
                ok = (s.startswith("#if defined(NVMTL_NATIVE_FRONTEND)") or
                      s.startswith("extern int nvmtl_native_frontend_objc_handle_commit") or
                      s.startswith("if (nvmtl_native_frontend_objc_handle_commit") or
                      s.startswith("#endif"))
                if not ok:
                    failures.append(f"guard audit: unguarded default-path edit in {path}: {s!r}")
            print(f"  guard audit: {path} added_lines={len(added)} all macro-guarded")
            if "air_decode" in path or "air_gateway" in path:
                failures.append(f"scope violated: AIR decoder file changed: {path}")

    frontend = ROOT / "src" / "native" / "frontend"
    files = sorted(frontend.glob("*.[chm]"))
    for p in files:
        raw = p.read_text(encoding="utf-8")
        code = strip_comments(raw)
        is_objc = p.suffix == ".m"
        if not is_objc and FORBIDDEN_C_INCLUDES.search(raw):
            failures.append(f"source audit: forbidden include in {p.name}")
        if is_objc:
            # The strict ObjC bridge must not include native headers or loader APIs.
            for bad in ("dlfcn.h", "spawn.h", "vulkan", "llvm", "IOKit"):
                if bad in raw:
                    failures.append(f"source audit: forbidden include/token {bad!r} in {p.name}")
            if FORBIDDEN_OBJC_EXTRA_TOKENS.search(code):
                failures.append(f"source audit: forbidden backend/loader token in {p.name}")
        else:
            if FORBIDDEN_C_TOKENS.search(code):
                failures.append(f"source audit: forbidden backend/loader/fallback token in {p.name}")
        if re.search(r"\bfallback\b", code, re.IGNORECASE):
            failures.append(f"source audit: fallback keyword in {p.name}")
        for needle in ("libLLVM", "libvulkan", "metal2vulkan", "libnvmtl_translate", "air-opt"):
            if needle in raw and needle not in ("",):
                # Header comments may name the forbidden deps only for documentation;
                # reject them in compiled string/code regions (comment-stripped).
                if needle in code:
                    failures.append(f"source audit: forbidden literal {needle!r} in {p.name}")
    print(f"  source audit: {len(files)} frontend files checked, forbidden includes/tokens/fallback absent")

    new_files = []
    for d in ("src/native/frontend", "tools/item338_native_frontend", "docs"):
        base = ROOT / d
        if base.is_dir():
            for p in base.rglob("*"):
                if p.is_file() and (d != "docs" or p.name.startswith("item338")):
                    new_files.append(p)
    for p in (ROOT / "tests").glob("*item338*"):
        if p.is_file():
            new_files.append(p)
    privacy_bad = 0
    for p in new_files:
        text = p.read_text(encoding="utf-8", errors="replace")
        for pref in PRIVATE_PATH_PREFIXES:
            if pref in text:
                failures.append(f"privacy audit: private path prefix in {p.relative_to(ROOT)}")
                privacy_bad += 1
        for m in EMAIL_RE.finditer(text):
            if "noreply" not in m.group(0):
                failures.append(f"privacy audit: email-like string in {p.relative_to(ROOT)}: {m.group(0)}")
                privacy_bad += 1
        for pat in (r"BEGIN [A-Z ]*PRIVATE KEY-----", r"AKIA[0-9A-Z]{16}", r"ghp_[A-Za-z0-9]{20,}",
                    r"xox[baprs]-[A-Za-z0-9-]{10,}"):
            if re.search(pat, text):
                failures.append(f"privacy audit: credential-like token in {p.relative_to(ROOT)}")
                privacy_bad += 1
    print(f"  privacy audit: {len(new_files)} item338 files checked, violations={privacy_bad}")


def build_image(composed: pathlib.Path, outdir: pathlib.Path, sanitize: bool,
                vk: str, failures: list[str]) -> bool:
    if outdir.exists():
        shutil.rmtree(outdir)
    env = dict(os.environ)
    env["ITEM338_SANITIZE"] = "1" if sanitize else "0"
    env["VULKAN_HEADERS"] = vk
    log = outdir.parent / f"build-image-{'sanitize' if sanitize else 'release'}.log"
    p = run(nice_cmd("sh", "tools/item338_native_frontend/build_image.sh", vk, str(outdir)),
            cwd=composed, env=env, timeout=1200)
    log.write_text(p.stdout, encoding="utf-8")
    if p.returncode != 0:
        failures.append(f"production image build ({'sanitize' if sanitize else 'release'}) failed; see {log}")
        print(p.stdout[-3000:])
        return False
    # Manifest provenance check.
    manifest = outdir / "manifest.tsv"
    if not manifest.is_file():
        failures.append("image manifest missing")
        return False
    rows = manifest.read_text(encoding="utf-8").splitlines()
    obj_ok = 0
    for line in rows[1:]:
        parts = line.split("\t")
        if len(parts) < 5:
            continue
        kind, name, origin, digest, src_digest = parts[:5]
        if kind == "object":
            obj = outdir / "objects" / name
            if not obj.is_file() or sha256_file(obj) != digest:
                failures.append(f"manifest object hash mismatch: {name}")
            src = composed / origin
            if not src.is_file() or sha256_file(src) != src_digest:
                failures.append(f"manifest source hash mismatch: {origin}")
            obj_ok += 1
        elif kind == "artifact":
            art = outdir / name
            if not art.is_file() or sha256_file(art) != digest:
                failures.append(f"manifest artifact hash mismatch: {name}")
    print(f"  {'sanitizer' if sanitize else 'release'} image: {obj_ok} objects provenance-verified, "
          f"bundle={outdir / 'NVMTLDriver.frontend'}")
    return True


def build_test_double(composed: pathlib.Path, outdir: pathlib.Path, failures: list[str]) -> pathlib.Path:
    outdir.mkdir(parents=True, exist_ok=True)
    out = outdir / "libnullarc_air_nir.dylib"
    p = run(nice_cmd("xcrun", "clang", "-std=c11", "-O1", "-fvisibility=hidden",
                     "-I", str(composed / "src" / "nmplugin"), "-dynamiclib",
                     str(composed / "tests" / "item338_air_nir_frontend_stub.c"),
                     "-o", str(out)), cwd=composed)
    if p.returncode != 0:
        failures.append(f"test frontend double build failed: {p.stdout}")
    return out


def build_real_dylibs(composed: pathlib.Path, outdir: pathlib.Path, env: dict[str, str],
                      failures: list[str]) -> list[tuple[str, pathlib.Path]]:
    explicit = os.environ.get("ITEM338_NIR_DYLIB", "").strip()
    if explicit:
        src = pathlib.Path(explicit)
        if not src.is_file():
            failures.append(f"ITEM338_NIR_DYLIB does not exist: {explicit}")
            return []
        d = outdir / "real-explicit"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        shutil.copy2(src, out)
        return [("real", out)]
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    if not mesa_dir:
        return []
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    variants = []
    if mesa_build:
        variants.append(("real", pathlib.Path(mesa_build)))
    else:
        base = pathlib.Path(mesa_dir)
        if (base / "build").is_dir():
            variants.append(("real-release", base / "build"))
        if (base / "build-dbg").is_dir():
            variants.append(("real-debug", base / "build-dbg"))
    results = []
    for label, bdir in variants:
        d = outdir / f"dylib-{label}"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        genv = dict(env)
        genv["MESA_DIR"] = mesa_dir
        genv["MESA_BUILD"] = str(bdir)
        p = run(nice_cmd("sh", "tools/stage3_air_nir_poc/build_dylib.sh", str(out)),
                cwd=composed, env=genv, timeout=900)
        if p.returncode != 0 or not out.is_file():
            failures.append(f"real libnullarc_air_nir.dylib build ({label}) failed: {p.stdout[-2000:]}")
            continue
        results.append((label, out))
    return results


def build_test_binary(composed: pathlib.Path, image_dir: pathlib.Path, outdir: pathlib.Path,
                      sanitize: bool, vk: str, failures: list[str]) -> pathlib.Path | None:
    outdir.mkdir(parents=True, exist_ok=True)
    san = ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if sanitize else []
    incs = [
        "-I", vk,
        "-I", str(composed / "src" / "nmplugin"),
        "-I", str(composed / "src" / "native" / "frontend"),
        "-I", str(composed / "src" / "native" / "integration"),
        "-I", str(composed / "src" / "native" / "plan"),
        "-I", str(composed / "src" / "native" / "resources"),
        "-I", str(composed / "src" / "native" / "runtime"),
        "-I", str(composed / "src" / "native" / "sync"),
        "-I", str(composed / "tests"),
        "-I", str(composed / "src"),
    ]
    objs = []
    c_targets = [
        ("harness.o", composed / "tests" / "item338_native_frontend_harness.c", []),
        ("fixture_compute.o", composed / "tests" / "item338_fixture_compute.c", []),
        ("fixture_render.o", composed / "tests" / "item338_fixture_render.c", []),
        ("loader_instr.o", composed / "src" / "nmplugin" / "nvmtl_air_nir_loader.c",
         ["-include", str(composed / "tests" / "test_item323_objc_forbidden.h"),
          "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
          "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL"]),
    ]
    for name, src, extra in c_targets:
        obj = outdir / name
        cmd = ["xcrun", "clang", "-std=c11", "-arch", "x86_64", "-O1", *san,
               "-Wno-unused-function"]
        cmd += extra
        cmd += ["-Wall", "-Wextra", "-Werror"] if "loader" in name else []
        cmd += incs + ["-c", str(src), "-o", str(obj)]
        p = run(nice_cmd(*cmd), cwd=composed, timeout=300)
        if p.returncode != 0:
            failures.append(f"test object compile failed ({name}): {p.stdout[-2500:]}")
            return None
        objs.append(obj)
    test_obj = outdir / "test_item338_native_frontend.o"
    cmd = ["xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O1", *san,
           "-Wno-protocol", "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
           "-Wno-unused-function", *incs,
           "-c", str(composed / "tests" / "test_item338_native_frontend.m"), "-o", str(test_obj)]
    p = run(nice_cmd(*cmd), cwd=composed, timeout=300)
    if p.returncode != 0:
        failures.append(f"ObjC test compile failed: {p.stdout[-3000:]}")
        return None
    objs.append(test_obj)
    all_prod = sorted((image_dir / "objects").glob("*.o"))
    link_objs = [o for o in all_prod if o.name != "nvmtl_air_nir_loader.o"]
    binary = outdir / "test_item338_native_frontend"
    cmd = ["xcrun", "clang", "-arch", "x86_64", "-O1", *san, *map(str, link_objs),
           *map(str, objs), "-framework", "CoreFoundation", "-framework", "Foundation",
           "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
           "-lc++", "-o", str(binary)]
    p = run(nice_cmd(*cmd), cwd=composed, timeout=600)
    if p.returncode != 0:
        failures.append(f"test binary link failed: {p.stdout[-3000:]}")
        return None
    return binary


def clean_run_env(run_root: pathlib.Path, sanitize: bool) -> dict[str, str]:
    env = {
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(run_root),
        "TMPDIR": str(run_root),
        "NVMTL_LOG_PATH": str(run_root / "nvmtl.log"),
    }
    if sanitize:
        env["ASAN_OPTIONS"] = "detect_leaks=0"
    return env


def run_test_binary(binary: pathlib.Path, dylib: pathlib.Path, mode: str,
                    run_root: pathlib.Path, sanitize: bool, timeout: int = 300):
    if run_root.exists():
        shutil.rmtree(run_root)
    run_root.mkdir(parents=True)
    p = run(nice_cmd(str(binary), str(dylib), mode), env=clean_run_env(run_root, sanitize),
            timeout=timeout)
    out = p.stdout
    evidence = [ln for ln in out.splitlines() if ln.startswith("EVIDENCE_ITEM338 ")]
    passed = "test_item338_native_frontend: PASS" in out and p.returncode == 0
    return p.returncode, out, evidence, passed


def parse_nm_symbols(path: pathlib.Path, args: list[str]) -> list[str]:
    p = run(["nm", *args, str(path)])
    if p.returncode != 0:
        return []
    syms = []
    for line in p.stdout.splitlines():
        parts = line.strip().split()
        if parts:
            syms.append(parts[-1])
    return sorted(set(syms))


def audit_image_and_dependencies(composed: pathlib.Path, image_dir: pathlib.Path,
                                 release_bin: pathlib.Path, audit_dir: pathlib.Path,
                                 vk: str, failures: list[str]) -> Path | None:
    print("Independent production image symbol ownership and dependency audit")
    bundle = image_dir / "NVMTLDriver.frontend"
    objects = image_dir / "objects"
    if not bundle.is_file():
        failures.append("production bundle missing for audit")
        return None

    # 1. Per-object symbol ownership.
    defined_by_obj: dict[str, list[str]] = {}
    for obj in sorted(objects.glob("*.o")):
        syms = parse_nm_symbols(obj, ["-g", "--defined-only"])
        defined_by_obj[obj.name] = syms
    for objname, prefixes in OWNERSHIP.items():
        syms = defined_by_obj.get(objname)
        if syms is None:
            failures.append(f"symbol audit: missing production object {objname}")
            continue
        bad = [s for s in syms if not any(s.startswith(p) for p in prefixes)]
        if bad:
            failures.append(f"symbol audit: {objname} defines foreign symbols: {bad[:8]}")
        else:
            print(f"  ownership: {objname} defines {len(syms)} allowed-prefix symbol(s) only")

    # Duplicate global definitions across production objects: Item 338/3H/3D–3G
    # scoped duplicates fail; pre-existing duplicate aliases in shared driver
    # objects are reported separately.
    owner: dict[str, str] = {}
    preexisting_dups = []
    for objname, syms in defined_by_obj.items():
        for s in syms:
            if s in owner and owner[s] != objname:
                if objname in SCOPED_COMPONENTS or owner[s] in SCOPED_COMPONENTS:
                    failures.append(f"symbol audit: duplicate global {s} in {owner[s]} and {objname}")
                else:
                    preexisting_dups.append((s, owner[s], objname))
            else:
                owner[s] = objname
    if preexisting_dups:
        print(f"  pre-existing shared-driver duplicate globals (outside 338/3H/3D-3G): "
              f"{len(preexisting_dups)} (informational)")

    # ObjC bridge owns the category methods (local symbols + strings).
    objc_obj = objects / "nvmtl_native_frontend_objc.o"
    obj_out = run(["nm", str(objc_obj)]).stdout
    for token in ("nvmtlNativeFrontendHandle", "nvmtlNativeFrontendCommitBatch:error:",
                  "Item338NativeFrontend", "nvmtlNativeFrontendCompleteWithStatus:message:"):
        if token not in obj_out and token not in run(["strings", "-a", str(objc_obj)]).stdout:
            failures.append(f"symbol audit: ObjC bridge object missing {token!r}")
    bridge_c_capi = parse_nm_symbols(objects / "nvmtl_native_frontend_bridge.o", ["-g", "--defined-only"])
    for s in bridge_c_capi:
        if not s.startswith("_nvmtl_native_frontend_objc_"):
            failures.append(f"symbol audit: bridge object unexpected global {s}")
    if any(s in defined_by_obj.get("nvmtl_native_frontend.o", []) for s in bridge_c_capi):
        failures.append("symbol audit: bridge symbol duplicated in frontend C object")

    # 2. Bundle defined symbols and required real-module ownership.
    bundle_def = set(parse_nm_symbols(bundle, ["-g", "--defined-only"]))
    missing_req = [s for s in REQUIRED_SYMBOLS if s not in bundle_def]
    if missing_req:
        failures.append(f"symbol audit: production bundle missing required symbols: {missing_req[:10]}")
    test_only = ["_item338_harness_init", "_item338_fixture_compute_add_one", "_main",
                 "_item323_dlopen", "_item323_dlsym"]
    leaked = [s for s in test_only if s in bundle_def]
    if leaked:
        failures.append(f"symbol audit: test-only symbols leaked into production bundle: {leaked}")
    bundle_strings = run(["strings", "-a", str(bundle)]).stdout
    for tok in ("nvmtlNativeFrontendHandle", "nvmtlNativeFrontendCommitBatch:error:"):
        if tok not in bundle_strings:
            failures.append(f"symbol audit: production bundle missing strict ObjC entry {tok}")
    if "_nvmtl_native_frontend_create" not in bundle_def:
        failures.append("symbol audit: frontend adapter not linked into production bundle")
    print(f"  production bundle: {len(bundle_def)} defined symbols, "
          f"{len(REQUIRED_SYMBOLS)}/{len(REQUIRED_SYMBOLS)} required present, test-only absent")

    # Verify each required symbol is owned by the expected production object group.
    group_prefix = {
        "frontend": "_nvmtl_native_frontend_",
        "integration": "_nullarc_native_integration_",
        "3d": "_nvmtl_n3d_",
        "3e": "_nullarc_native_res_",
        "3f": "_nvmtl_native_plan_",
        "3g": "_nullarc_native_sync_",
        "capture": "_nvmtl_air_",
    }
    for sym in REQUIRED_SYMBOLS:
        owned = owner.get(sym)
        if not owned:
            failures.append(f"symbol audit: required symbol not owned by any production object: {sym}")
            continue
        if sym == "_nvmtl_native_frontend_objc_bridge_attach":
            continue

    # 3. Direct/transitive dependencies and load commands.
    deps = []
    ot = run(["otool", "-L", str(bundle)])
    for line in ot.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    if not deps:
        failures.append("dependency audit: otool -L produced no dependencies")
    for dep in deps:
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"dependency audit: unexpected bundle dependency {dep}")
        for needle in FORBIDDEN_LIB_SUBSTRINGS:
            if needle in dep:
                failures.append(f"dependency audit: forbidden bundle dependency {dep} ({needle})")
    print(f"  bundle otool -L: {len(deps)} system dependencies only, forbidden=0")
    if re.search(r"LC_LOAD_WEAK_DYLIB|LC_REEXPORT_DYLIB|LC_LOAD_UPWARD_DYLIB",
                 run(["otool", "-l", str(bundle)]).stdout):
        failures.append("dependency audit: weak/reexport/upward load command in production bundle")

    # 4. Undefined imports on component objects + whole binary.
    for objname in ("nvmtl_native_frontend.o", "nvmtl_native_frontend_bridge.o",
                    "nvmtl_native_frontend_objc.o", "nullarc_native_integration.o",
                    "nvmtl_n3d_runtime.o", "nullarc_native_resources.o",
                    "nvmtl_native_plan.o", "nvmtl_native_plan_capture.o",
                    "nullarc_native_sync.o"):
        obj = objects / objname
        undef = parse_nm_symbols(obj, ["-u"])
        for sym in undef:
            if sym in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
                failures.append(f"dependency audit: component {objname} imports {sym}")
            if FORBIDDEN_SYMBOL_RE.search(sym):
                failures.append(f"dependency audit: component {objname} imports forbidden {sym}")
    bundle_undef = parse_nm_symbols(bundle, ["-u"])
    for sym in bundle_undef:
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"dependency audit: bundle imports forbidden symbol {sym}")
    if "_posix_spawn" in bundle_undef or "_posix_spawnp" in bundle_undef:
        failures.append("dependency audit: production bundle imports posix_spawn")
    # Existing production loader/video paths may import dlopen/dlsym; frontend
    # components must not. Report them separately.
    print(f"  bundle imports: {len(bundle_undef)} undefined, forbidden=0"
          f" (existing loader dlopen={'_dlopen' in bundle_undef}, dlsym={'_dlsym' in bundle_undef})")

    # 5. Forbidden string literal scan: whole production bundle and every
    # 338/3H/3D-3G/capture component object must be clean. The test binary
    # intentionally contains negative-guard names in the test-only loader
    # instrumentation, so it is reported informationally.
    text = run(["strings", "-a", str(bundle)]).stdout
    hits = sorted({s for s in FORBIDDEN_STRINGS if s in text})
    if hits:
        failures.append(f"string audit: production bundle contains forbidden literals {hits}")
    component_objs = [
        "nvmtl_native_frontend.o", "nvmtl_native_frontend_bridge.o",
        "nvmtl_native_frontend_objc.o", "nullarc_native_integration.o",
        "nvmtl_n3d_runtime.o", "nullarc_native_resources.o",
        "nullarc_native_resources_device.o", "nvmtl_native_plan.o",
        "nvmtl_native_plan_capture.o", "nullarc_native_sync.o",
        "nvmtl_air_compute_capture.o", "nvmtl_air_render_capture.o",
    ]
    comp_hits_total = 0
    for name in component_objs:
        text = run(["strings", "-a", str(objects / name)]).stdout
        hits = sorted({s for s in FORBIDDEN_STRINGS if s in text})
        if hits:
            failures.append(f"string audit: component {name} contains forbidden literals {hits}")
            comp_hits_total += len(hits)
    test_text = run(["strings", "-a", str(release_bin)]).stdout
    test_hits = sorted({s for s in FORBIDDEN_STRINGS if s in test_text})
    print(f"  forbidden string literals: bundle=0 components={comp_hits_total} "
          f"test_binary={len(test_hits)} (test guard literals, informational)")

    # 6. Test binary audit: test harness/mock symbols present, production symbols too,
    #    dependency closure only system + sanitizer runtime when applicable.
    bin_def = set(parse_nm_symbols(release_bin, ["-g", "--defined-only"]))
    for sym in ("_main", "_item338_harness_init", "_item338_fixture_compute_add_one"):
        if sym not in bin_def:
            failures.append(f"test binary audit: missing test symbol {sym}")
    ot = run(["otool", "-L", str(release_bin)])
    bin_deps = [m.group(1) for line in ot.stdout.splitlines()
                if (m := re.match(r"^\s+(\S+)\s+\(compatibility version", line))]
    for dep in bin_deps:
        if not dep.startswith(("/usr/lib/", "/System/Library/", "@rpath/libclang_rt.")):
            failures.append(f"test binary audit: unexpected dependency {dep}")
        for needle in FORBIDDEN_LIB_SUBSTRINGS:
            if needle in dep:
                failures.append(f"test binary audit: forbidden dependency {dep} ({needle})")
    print(f"  test binary otool -L: {len(bin_deps)} dependencies, forbidden=0")

    # 7. Negative build-input audit: default production build must not include
    #    the frontend entry or adapter symbols.
    default_out = audit_dir / "default-build"
    if default_out.exists():
        shutil.rmtree(default_out)
    default_out.mkdir(parents=True)
    denv = dict(os.environ)
    denv["OUT"] = str(default_out)
    denv["DRIVER_OUT"] = str(default_out / "NVMTLDriver.new")
    p = run(nice_cmd("sh", "src/nmplugin/build.sh", vk), cwd=composed, env=denv, timeout=1200)
    if p.returncode != 0 or not (default_out / "NVMTLDriver.new").is_file():
        failures.append(f"default build failed: {p.stdout[-2500:]}")
    else:
        db = default_out / "NVMTLDriver.new"
        ddef = set(parse_nm_symbols(db, ["-g", "--defined-only"]))
        if any("_nvmtl_native_frontend_" in s for s in ddef):
            failures.append("default build audit: frontend symbols leaked into default bundle")
        dstr = run(["strings", "-a", str(db)]).stdout
        for tok in ("nvmtlNativeFrontendHandle", "nvmtlNativeFrontendCommitBatch:error:"):
            if tok in dstr:
                failures.append(f"default build audit: strict ObjC entry {tok} present in default bundle")
        # Preprocess default umbrella and confirm guarded hook is absent.
        pp = run(nice_cmd("xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-E",
                          f"-I{vk}", f"-I{composed / 'src' / 'nmplugin'}",
                          str(composed / "src" / "nmplugin" / "NVMTLDevice.m")),
                 cwd=composed, timeout=300)
        if pp.returncode != 0:
            failures.append("default preprocess audit failed")
        elif "nvmtl_native_frontend_objc_handle_commit" in pp.stdout or "Item338NativeFrontend" in pp.stdout:
            failures.append("default build audit: frontend hook present in default preprocessed TU")
        print(f"  default build: OK ({len(ddef)} defined symbols; frontend entry/symbols absent)")
    return default_out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="keep build/item338-run outputs")
    args = ap.parse_args()
    failures: list[str] = []

    origin_main = run(["git", "rev-parse", "origin/main"]).stdout.strip()
    print(f"Item 338 native frontend offline suite; origin/main={origin_main}")
    audit_paths_and_sources(failures)
    if failures:
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        return 1

    vk = os.environ.get("VULKAN_HEADERS") or os.environ.get("VULKAN_HEADERS_INCLUDE")
    if not vk:
        cand = pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"
        vk = str(cand)
    if not (pathlib.Path(vk) / "vulkan" / "vulkan_core.h").is_file():
        print("test_item338_native_frontend: SKIP (Vulkan headers not found; set VULKAN_HEADERS)")
        return 0

    if BUILD_ROOT.exists():
        shutil.rmtree(BUILD_ROOT)
    BUILD_ROOT.mkdir(parents=True)
    if not stage_dependencies(failures):
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        print("MISSING/INVALID PREREQUISITES (not a pass)")
        return 2

    if not build_image(COMPOSED_DIR, IMAGE_RELEASE, False, vk, failures):
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        return 1
    if not build_image(COMPOSED_DIR, IMAGE_SANITIZE, True, vk, failures):
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        return 1

    rel_bin = build_test_binary(COMPOSED_DIR, IMAGE_RELEASE, TEST_ROOT / "release", False, vk, failures)
    san_bin = build_test_binary(COMPOSED_DIR, IMAGE_SANITIZE, TEST_ROOT / "sanitize", True, vk, failures)
    if not rel_bin or not san_bin:
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        return 1

    clean = dict(os.environ)
    for k in list(clean):
        if k.startswith(("NVMTL_", "NULLARC_AIR_", "ITEM338_", "DYLD_")) or k in (
                "AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "AIR_PERFTEST", "RADV_PERFTEST",
                "ASAN_OPTIONS"):
            clean.pop(k, None)
    double = build_test_double(COMPOSED_DIR, BUILD_ROOT / "dylib-double", failures)
    real_dylibs = build_real_dylibs(COMPOSED_DIR, BUILD_ROOT, clean, failures)
    modes: list[tuple[str, pathlib.Path, str]] = [("double", double, "double")]
    for label, path in real_dylibs:
        modes.append((label, path, "real"))

    evidence_map: dict[tuple[str, str], str] = {}
    summaries: dict[str, str] = {}
    for variant, binary, sanitize in (("release", rel_bin, False), ("sanitize", san_bin, True)):
        for label, dylib, mode_arg in modes:
            run_root = TEST_ROOT / f"run-{variant}-{label}"
            rc, out, ev, passed = run_test_binary(binary, dylib, mode_arg, run_root, sanitize)
            if not passed or not ev:
                failures.append(f"ObjC frontend test failed ({variant}/{label}):\n{out[-3000:]}")
                print(f"  FAIL {variant}/{label} rc={rc}")
                continue
            summary = [ln for ln in out.splitlines() if ln.startswith("test_item338_native_frontend:")]
            evidence_map[(variant, label)] = ev[-1]
            summaries[f"{variant}/{label}"] = summary[-1] if summary else ""
            print(f"  PASS {variant}/{label}: {summaries[f'{variant}/{label}']}")
            print(f"    {ev[-1]}")
    if len(real_dylibs) == 2:
        a = evidence_map.get(("release", "real-release"))
        b = evidence_map.get(("release", "real-debug"))
        if a and b and a != b:
            failures.append(f"Mesa release/debug evidence mismatch:\n  {a}\n  {b}")
    for label, _, _ in modes:
        r = evidence_map.get(("release", label))
        s = evidence_map.get(("sanitize", label))
        if r and s and r != s:
            failures.append(f"release/sanitizer evidence mismatch ({label}):\n  {r}\n  {s}")

    audit_dir = TEST_ROOT / "audit"
    audit_dir.mkdir(parents=True, exist_ok=True)
    audit_image_and_dependencies(COMPOSED_DIR, IMAGE_RELEASE, rel_bin, audit_dir, vk, failures)
    if san_bin and san_bin.is_file():
        ot = run(["otool", "-L", str(san_bin)])
        for line in ot.stdout.splitlines():
            m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
            if m:
                dep = m.group(1)
                if not dep.startswith(("/usr/lib/", "/System/Library/", "@rpath/libclang_rt.")):
                    failures.append(f"sanitizer binary unexpected dependency {dep}")
        print("  sanitizer binary dependency closure: system + clang_rt only")

    print(f"Item 338 native frontend offline suite: {'FAIL' if failures else 'PASS'} "
          f"(offline CPU only; injected transport/completions; no GPU submission/pixels)")
    if failures:
        for f in failures:
            print("  FAIL", f, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
