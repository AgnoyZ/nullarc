#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""check_core_arch.py -- gate G1 for src/phxbringup/core: the architecture IS the rule set.

The core is pure C++17 over the phx_os_* contract (os_iface.h). This script makes each rule a check, so that "pure"
is a measured property and not a claim:

  R1  only backend_iokit.cpp includes an OS header (IOKit / libkern / kern / pexpert / sys / mach)
  R2  nothing else under core/ calls an OS or libc service directly (IOLog, IOMalloc, bzero, ...)
  R3  core/mm, core/vm, core/sched, core/ip carry no C++ standard library (no std::, no <c*> / STL header)
  R4  at most MAX_PRIMITIVES phx_os_* functions in the contract, lifecycle (ctx_create / ctx_destroy) excluded
  R5  the simulator's header is included only inside #ifdef PHX_OS_SIM: the kext never sees the simulator
  R6  the contract's own static assertions hold (compiled: an assertion in a header is only as good as a build)
  R7  core/mm compiles with NO standard C++ headers at all (-nostdinc++), -Wall -Wextra -Werror
  R8  backend_iokit.cpp compiles under the kernel flags WITHOUT PHX_OS_SIM, same -Werror discipline

And, for the core built under build.sh's kernel flags (--audit-kext DIR, gate G4). DIR holds the .o files and the
linked image core_v2; the gate compiles nothing itself:

  K1  the pure core (every DIR/*.o except backend_iokit.o) names NO OS service: every symbol it leaves undefined is
      its own (phx::...), a phx_os_* contract function, or one of the compiler's own runtime helpers that -fno-builtin
      emits for a struct copy / stack protection (__bzero, __memcpy_chk, memcpy, __stack_chk_*). That set is closed:
      anything else under core/mm is a direct OS call that the R2 text scan missed.
  K2  backend_iokit.cpp, the one file allowed to touch the OS, imports only symbols with PROVEN provenance: every
      symbol it leaves undefined (beyond the core's own) is imported by the LIVE kext too. The live set is measured,
      not assumed: the pinned PhxBringup.cpp is staged with tools/build34_uma_stage.py and compiled to an object in
      a scratch directory (no bundle, nothing installed or loaded), and its import table is the baseline -- symbols
      that are running on the machine right now. It is 380 symbols, the count recorded for the live binary. A symbol
      the backend uses beyond that set is a FAIL and must be justified in the allow-list below, by name, or removed.
  K3  no C++ runtime and no STL anywhere: __cxa_*, operator new / delete, _Unwind*, __gxx_personality*, std::
  K4  every function's stack frame is <= FRAME_CAP bytes, read from the object's code (the prologue's sub)
  K5  every undefined external of the linked image is EXPORTED by the live
      /System/Library/KernelCollections/BootKernelExtensions.kc -- a kext can only load if the running kernel
      collection provides every symbol it imports, so the image is checked against the machine it will run on

Why K2 is "the live kext imports it" and not "it is declared in a KPI header": the public KPI headers declare a
symbol, but which of them the kernel actually exports to a third-party kext is the kernel's business, and the
headers are not a list of it. The live kext's import table IS that list for this machine. (A header-text search was
tried first and mis-attributed bzero to a Bluetooth header: a regex over headers is not evidence.)

Exit status is 0 only when every rule passes. --scan-only / --compile-only select a half; --audit-kext DIR runs K1-K3.

Why -Werror=atomic-memory-ordering (R7 / R8): clang warns when __atomic_load_n / __atomic_store_n is given
__ATOMIC_ACQ_REL -- and then emits code that ignores the memory-order argument. That silently miscompiled an
accessor in this port (a doorbell register read returned an uninitialised stack slot). A warning that marks a
silent miscompile has to be an error.
"""

import argparse
import hashlib
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CORE = os.path.join(ROOT, "src", "phxbringup", "core")
V2 = os.path.join(ROOT, "src", "phxbringup", "v2")
CONTRACT = os.path.join(CORE, "os_iface.h")

MAX_PRIMITIVES = 20
IOKIT_BACKEND = "backend_iokit.cpp"
BACKENDS = (IOKIT_BACKEND, "backend_sim.cpp")

# R1: header paths that belong to the kernel / OS, matched on the include's path parts.
OS_HEADER = re.compile(r"^(IOKit|libkern|kern|pexpert|sys|mach|DeviceSupport|kds|osan|Availability)(/|\.|$)")
# R2: services that must go through the contract (a whole identifier followed by "(").
BANNED_SYMBOLS = [
    "IOLog", "IOLogv", "IOLogDebug", "IOLogError", "os_log", "OSLog",
    "IOMalloc", "IOMallocAligned", "IOMallocContiguous", "IOFree",
    "IOSleep", "IODelay", "IODelayAndSleep", "mach_absolute_time", "absolutetime_to_nanoseconds",
    "OSAddAtomic", "OSAddAtomic64", "OSCompareAndSwap", "OSCompareAndSwap64", "OSBitOrAtomic", "OSBitAndAtomic",
    "bzero", "bcopy", "bcmp", "memcpy", "memset", "memmove", "memcmp", "strlen", "snprintf", "vsnprintf",
    "IOLockAlloc", "IOLockFree", "IOLockLock", "IOLockUnlock", "IOLockSleep", "IOLockWakeup", "IOLockTryLock",
    "kernel_task", "current_task", "proc_name", "ml_delay", "cpu_delay", "assert_wait", "thread_block",
]
# R3: the pure layers, and what counts as the C++ standard library there.
NO_STD_DIRS = ("mm", "vm", "sched", "ip")
STD_HEADER = re.compile(r"^(c[a-z]+|algorithm|array|atomic|bitset|chrono|deque|functional|iterator|limits|list|map|"
                        r"memory|new|numeric|queue|set|sstream|string|thread|tuple|type_traits|typeinfo|"
                        r"unordered_map|unordered_set|utility|vector)$")
STD_TOKEN = re.compile(r"\bstd\s*::")
# R4
LIFECYCLE = ("phx_os_ctx_create", "phx_os_ctx_destroy")
# R4: one contract function declaration -- a return type, then the name, then its argument list. Anything that is
# not a declaration (a comment, a macro, an inline helper) does not count.
DECL = re.compile(r"^\s*(?:[A-Za-z_][A-Za-z0-9_]*[ \t\*]+)+\**\s*(phx_os_[a-z0-9_]+)[ \t]*\(")
# K1: what -fno-builtin makes the compiler emit for ordinary C++ (struct copies, zero-init) and the stack
# protector. Closed: anything else the pure core leaves undefined is a direct OS call.
COMPILER_HELPERS = {
    "___bzero", "_bzero", "___memcpy_chk", "_memcpy", "_memmove", "___memmove_chk",
    "___stack_chk_fail", "___stack_chk_guard", "___stack_chk_fail_darwin",
}
CORE_PREFIXES = ("_phx_os_",)   # and the mangled phx:: namespaces, matched by pattern
CORE_PATTERN = re.compile(r"^_+ZN(K)?(3phx|12phx_os_sim)")
KPI_PATTERN = re.compile(r"^_+com\.apple\.kpi\.")
CPP_RUNTIME = re.compile(r"(__cxa_|_Unwind|__gxx_personality|__cxa_guard|_ZSt|_ZNSt|_ZNKSt|_ZdlPv|_Znwm|_Znam|_ZdaPv)")
FRAME_CAP = 1024
LIVE_IMPORTED = 380   # the staged pinned build's imports, measured afresh by live_imports()
LIVE_4A5DC6E3_IMPORTED = 382   # the live 4A5DC6E3 image's `nm -u`, the reference the v2 bundle is diffed against

# The pinned driver: the live-verified baseline, never edited. Read (and compiled to an object in a scratch
# directory) only to measure what the live kext imports and to slice its BO code for the parity test.
PINNED = os.path.join(ROOT, "src", "phxbringup", "PhxBringup.cpp")
PINNED_SHA256 = "81f45aa2e8166bc6ebed4106129bebebfd70f9b4bbea6dbe389be46263e3c699"


def fail(rule, where, what):
    print("FAIL [%s] %s: %s" % (rule, where, what))
    return 1


def blank(text):
    """Comments and string literals blanked (line numbers kept): a banned name inside one is not a call."""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        elif text[i] in "\"'":
            q, j = text[i], i + 1
            while j < n and text[j] != q and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(q + q)
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def sources():
    found = []
    for base, _dirs, files in os.walk(CORE):
        for f in files:
            if f.endswith((".h", ".hpp", ".cpp", ".c", ".cc")):
                found.append(os.path.relpath(os.path.join(base, f), CORE))
    return sorted(found)


def scan():
    bad = 0
    files = sources()
    if not files:
        return fail("R0", CORE, "no sources found")
    for rel in files:
        with open(os.path.join(CORE, rel), "r", encoding="utf-8") as fh:
            raw = fh.read()
        text = blank(raw)
        top = rel.split(os.sep)[0] if os.sep in rel else ""
        is_iokit = rel == IOKIT_BACKEND

        for i, line in enumerate(text.split("\n"), 1):
            m = re.match(r'\s*#\s*include\s*([<"])([^>"]+)[>"]', line)
            if m:
                kind, inc = m.group(1), m.group(2)
                if OS_HEADER.match(inc) and not is_iokit:
                    bad += fail("R1", "%s:%d" % (rel, i), "OS header <%s> outside %s" % (inc, IOKIT_BACKEND))
                if top in NO_STD_DIRS and kind == "<" and STD_HEADER.match(inc):
                    bad += fail("R3", "%s:%d" % (rel, i), "standard C++ header <%s> under core/%s" % (inc, top))
        # R2 is a rule for the core, not for its backends: a backend is what stands between the core and the
        # OS, so backend_iokit.cpp (KPI) and backend_sim.cpp (libc) are where the direct calls belong.
        if not rel in BACKENDS:
            for sym in BANNED_SYMBOLS:
                for m in re.finditer(r"(?<![A-Za-z0-9_])" + re.escape(sym) + r"[ \t]*\(", text):
                    bad += fail("R2", "%s:%d" % (rel, text.count("\n", 0, m.start()) + 1),
                                "direct call to %s(): go through the phx_os contract" % sym)
        if top in NO_STD_DIRS:
            for m in STD_TOKEN.finditer(text):
                bad += fail("R3", "%s:%d" % (rel, text.count("\n", 0, m.start()) + 1),
                            "std:: under core/%s (no C++ standard library in this layer)" % top)
        # R5: os_iface_sim.h may be included only inside #ifdef PHX_OS_SIM, so the kext never sees the simulator.
        # (Read from `raw`: blank() empties string literals, and an #include's path IS a string literal. The
        # first version of this check searched the blanked text and so never found a single include.)
        if rel not in ("os_iface_sim.h",) + BACKENDS:
            stack = []
            for i, raw_line in enumerate(raw.split("\n"), 1):
                if re.match(r"\s*#\s*(if|ifdef|ifndef|elif)\b", raw_line):
                    stack.append(bool(re.search(r"\bPHX_OS_SIM\b", raw_line)))
                elif re.match(r"\s*#\s*endif\b", raw_line) and stack:
                    stack.pop()
                elif re.match(r'\s*#\s*include\s*"[./]*os_iface_sim\.h"', raw_line) and not any(stack):
                    bad += fail("R5", "%s:%d" % (rel, i), "includes os_iface_sim.h outside #ifdef PHX_OS_SIM")

    # R4: declared primitives, outside the contract's PHX_OS_SIM block, lifecycle excluded.
    with open(CONTRACT, "r", encoding="utf-8") as fh:
        contract = blank(fh.read())
    sim_depth, declared = 0, set()
    for line in contract.split("\n"):
        if re.match(r"\s*#\s*if(?:def)?\b.*\bPHX_OS_SIM\b", line):
            sim_depth += 1
            continue
        if re.match(r"\s*#\s*endif\b", line) and sim_depth > 0:
            sim_depth -= 1
            continue
        if sim_depth > 0:
            continue
        m = DECL.match(line)
        if m and not re.match(r"\s*(static\b|inline\b|#)", line):
            declared.add(m.group(1))
    primitives = sorted(declared - set(LIFECYCLE))
    print("R4  %d phx_os_* primitives (cap %d, lifecycle excluded): %s" % (len(primitives), MAX_PRIMITIVES, " ".join(primitives)))
    if len(primitives) > MAX_PRIMITIVES:
        bad += fail("R4", "os_iface.h", "%d primitives, cap is %d" % (len(primitives), MAX_PRIMITIVES))
    if bad == 0:
        print("R1-R5  scan clean over %d files" % len(files))
    bad += scan_shell()
    return bad


# ---- the v2 shell (R9): the one tree that may include both core/ and <IOKit/...>, and must stay thin ----------
SHELL_FORBIDDEN = ("vmPte", "ptTablePhys", "ptTable", "vmBind", "vmFlushTlb", "ringPut", "gpuSubmit", "ringEmit",
                   "umaAlloc", "umaQuarantine", "memCharge", "memUncharge", "reapZombies", "deferZombie",
                   "highUmaAlloc", "smwSend")
STD_INCLUDE = re.compile(r"^\s*#\s*include\s*<(vector|string|map|memory|algorithm|mutex|thread|atomic|new|type_traits|initializer_list|utility)>")


def scan_shell():
    """R9: v2/ is the thin shell. It may speak IOKit and it may call core/, but an algorithm that already lives
    under core/ may not be re-implemented here: the gate names the functions that would mean a duplicate."""
    bad, files, lines = 0, [], 0
    for base, _dirs, names in os.walk(V2):
        for n in sorted(names):
            if n.endswith((".h", ".hpp", ".cpp", ".c")):
                files.append(os.path.join(base, n))
    if not files:
        return fail("R9", V2, "the v2 shell tree is missing")
    for path in files:
        rel = os.path.relpath(path, ROOT)
        with open(path, "r", encoding="utf-8") as fh:
            raw = fh.read()
        lines += raw.count("\n") + 1
        text = blank(raw)
        for i, line in enumerate(raw.split("\n"), 1):
            if STD_INCLUDE.match(line):
                bad += fail("R9", "%s:%d" % (rel, i), "a standard C++ header in the kernel shell")
        for tok in SHELL_FORBIDDEN:
            for m in re.finditer(r"(?<![A-Za-z0-9_])" + re.escape(tok) + r"[ \t]*\(", text):
                bad += fail("R9", "%s:%d" % (rel, text.count("\n", 0, m.start()) + 1),
                            "%s(): an algorithm core/ owns, re-implemented in the shell" % tok)
    if lines > 4000:
        bad += fail("R9", V2, "%d lines: the shell is not thin any more (cap 4000)" % lines)
    else:
        print("R9  v2 shell: %d files, %d lines, no core algorithm duplicated" % (len(files), lines))
    return bad


def compile_half(kernel_sdk):
    bad = 0
    cxx = os.environ.get("CXX", "clang++")
    sdk = kernel_sdk or os.environ.get("KERNEL_SDK") or os.path.join(os.path.expanduser("~"), "NootedRed", "MacKernelSDK")
    strict = ["-std=c++17", "-fno-rtti", "-fno-exceptions", "-nostdinc++", "-Wall", "-Wextra", "-Werror",
              "-Werror=atomic-memory-ordering", "-fsyntax-only", "-I", CORE]

    # R7 compiles every unit of every pure layer -- core/mm, core/vm, core/sched, core/ip -- with NO standard C++
    # headers at all. A layer with no units yet is nothing to check (stated as such: not a crash, not a silent
    # pass); every unit that exists in any of them is compiled, so a layer cannot escape the gate by being new.
    r7_bad = 0
    r7_per_layer = []
    for layer in NO_STD_DIRS:
        d = os.path.join(CORE, layer)
        units = sorted(f for f in os.listdir(d) if f.endswith(".cpp")) if os.path.isdir(d) else []
        failed = 0
        for u in units:
            r = subprocess.run([cxx] + strict + [os.path.join(d, u)], capture_output=True, text=True)
            if r.returncode != 0:
                failed += 1
                r7_bad += fail("R7", layer + "/" + u, "does not compile under the core flags\n" + r.stderr.strip()[:1500])
        r7_per_layer.append((layer, len(units), failed))
    bad += r7_bad
    if r7_bad == 0:
        total = sum(n for _, n, _ in r7_per_layer)
        detail = ", ".join("%s %d" % (layer, n) for layer, n, _ in r7_per_layer)
        if total:
            print("R7  core/{mm,vm,sched,ip}: %d units compile with no standard C++ headers, -Werror (%s)" % (total, detail))
        else:
            print("R7  core/{mm,vm,sched,ip} have no translation units yet: nothing to compile")

    headers = os.path.join(sdk, "Headers")
    if not os.path.isdir(headers):
        # R6 / R8 need the kernel headers; without them the gate must fail, never pass silently.
        return bad + fail("R8", headers, "kernel SDK headers not found (set KERNEL_SDK): the IOKit backend is NOT verified")
    kflags = ["-arch", "x86_64", "-mmacosx-version-min=11.0", "-mkernel", "-fno-builtin", "-fno-common", "-nostdinc",
              "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE", "-DAPPLE", "-DNeXT", "-Os", "-fapple-kext",
              "-I" + headers]
    r = subprocess.run([cxx] + kflags + strict + [os.path.join(CORE, IOKIT_BACKEND)], capture_output=True, text=True)
    if r.returncode != 0:
        bad += fail("R8", IOKIT_BACKEND, "does not compile under the kernel flags without PHX_OS_SIM\n" + r.stderr.strip()[:1500])
    else:
        print("R8  %s compiles under the kernel flags without PHX_OS_SIM" % IOKIT_BACKEND)
    if bad == 0:
        print("R6  contract static assertions hold (every unit above includes os_iface.h)")
    return bad


def frames_of(obj):
    """Function -> stack frame bytes, read from each function's PROLOGUE in the object's code.

    clang, x86-64: the prologue is `pushq %rbp`, `movq %rsp, %rbp`, any number of `pushq %rXX` (callee-saved
    registers), then ONE stack adjustment: `subq $N, %rsp`, or for a frame past a page `movl $N, %eax` followed by
    `callq ___chkstk_darwin` + `subq %rax, %rsp`. The prologue ends at the first instruction outside that set.

    Only the prologue counts. An earlier reader took the largest `movl $imm, %eax` / `subq $imm, %rsp` anywhere in
    the function and reported a 4 GB frame for classifyWindows: the `movl $0xfffffdff, %eax` there is a bit mask,
    not a frame. (clang's own -Wframe-larger-than had passed the same objects.) The self-test now pins this."""
    text = subprocess.run(["otool", "-tv", obj], capture_output=True, text=True).stdout
    insns, fn = [], None
    functions = []
    for line in text.split("\n"):
        label = re.match(r"^\s*(_[A-Za-z0-9_$.]+):\s*$", line)
        if label:
            if fn is not None:
                functions.append((fn, insns))
            fn, insns = label.group(1), []
            continue
        m = re.match(r"^\s*[0-9a-fA-F]+\s+(\S+)(?:\s+(.*?))?\s*(?:##.*)?$", line)
        if m and fn is not None:
            insns.append((m.group(1), (m.group(2) or "").strip()))
    if fn is not None:
        functions.append((fn, insns))

    frames = {}
    for fn, insns in functions:
        i, size, seen_rbp = 0, 0, False
        while i < len(insns):
            mnem, ops = insns[i]
            if mnem == "pushq" and ops == "%rbp" and i == 0:
                i += 1
            elif mnem == "movq" and ops == "%rsp, %rbp" and not seen_rbp and i <= 1:
                seen_rbp, i = True, i + 1
            elif mnem == "pushq" and re.match(r"^%r(ax|cx|dx|bx|bp|si|di|8|9|10|11|12|13|14|15)$", ops):
                i += 1
            elif mnem == "subq" and re.match(r"^\$0x[0-9a-fA-F]+, %rsp$", ops):
                size = int(re.match(r"^\$0x([0-9a-fA-F]+)", ops).group(1), 16)
                break
            elif (mnem == "movl" and re.match(r"^\$0x[0-9a-fA-F]+, %eax$", ops) and i + 2 < len(insns)
                  and insns[i + 1][0] == "callq" and insns[i + 2] == ("subq", "%rax, %rsp")):
                size = int(re.match(r"^\$0x([0-9a-fA-F]+)", ops).group(1), 16)
                break
            else:
                break   # the prologue is over
        if size:
            frames[fn] = size
    return frames


def undefined_of(path):
    """The undefined symbols `nm -u` reports for an object or image, as a sorted list of names."""
    r = subprocess.run(["nm", "-u", path], capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return sorted(set(line.split()[-1] for line in r.stdout.split("\n") if line.strip()))


def defined_of(path):
    r = subprocess.run(["nm", "-U", path], capture_output=True, text=True)
    return set(line.split()[-1] for line in r.stdout.split("\n") if line.strip())


def live_imports(kernel_sdk):
    """The live kext's import table, measured: the pinned PhxBringup.cpp, staged with build34_uma_stage (the
    UMA + telemetry image that is running), compiled to ONE object in a scratch directory under build.sh's own
    flags. No bundle is made, nothing is installed, nothing is loaded. Returns (sorted names, object path) or
    (None, reason)."""
    import tempfile
    if not (kernel_sdk and os.path.isdir(os.path.join(kernel_sdk, "Headers"))):
        return None, "kernel SDK headers not found"
    with open(PINNED, "rb") as fh:
        raw = fh.read()
    if hashlib.sha256(raw).hexdigest() != PINNED_SHA256:
        return None, "PhxBringup.cpp is not the pinned file"
    sys.path.insert(0, os.path.join(ROOT, "tools"))
    import build34_uma_stage as stage
    tmp = tempfile.mkdtemp(prefix="phx_live_imports_")
    try:
        src, obj = os.path.join(tmp, "uma_staged.cpp"), os.path.join(tmp, "uma_staged.o")
        with open(src, "wb") as fh:
            fh.write(stage.stage_driver(raw))
        cmd = ["clang++", "-arch", "x86_64", "-mmacosx-version-min=11.0", "-mkernel", "-fno-builtin", "-fno-common",
               "-nostdinc", "-I" + os.path.join(kernel_sdk, "Headers"), "-I" + os.path.join(ROOT, "src", "phxbringup"),
               "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE", "-DAPPLE", "-DNeXT", "-Os", "-w", "-std=c++17",
               "-fapple-kext", "-fno-rtti", "-fno-exceptions", "-c", src, "-o", obj]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            return None, "the pinned driver does not compile: " + r.stderr.strip()[:400]
        names = undefined_of(obj)
        if names is None:
            return None, "nm failed on the staged object"
        return names, obj
    finally:
        for f in os.listdir(tmp):
            try:
                os.remove(os.path.join(tmp, f))
            except OSError:
                pass
        try:
            os.rmdir(tmp)
        except OSError:
            pass


def audit_kext(directory, kernel_sdk=None):
    """K1-K4 over the core's objects and its linked image."""
    bad = 0
    directory = os.path.abspath(directory)
    image = os.path.join(directory, "core_v2")
    objs = sorted(f for f in os.listdir(directory) if f.endswith(".o") and f != "kmod_info.o")
    if not os.path.isfile(image):
        return fail("K1", image, "not linked")
    if not objs:
        return fail("K1", directory, "no object files")

    # ---- K3 on the linked image: the C++ runtime never gets in at all
    undefined = undefined_of(image) or []
    cpp = [u for u in undefined if CPP_RUNTIME.search(u) and not CORE_PATTERN.search(u)]
    for u in cpp:
        bad += fail("K3", image, "C++ runtime / STL symbol referenced: %s" % u)
    if not cpp:
        print("K3  %d undefined symbols in the image, none from the C++ runtime or the STL" % len(undefined))

    # ---- K1: the pure core names no OS service
    pure = [o for o in objs if o != "backend_iokit.o"]
    backend = "backend_iokit.o" if "backend_iokit.o" in objs else None
    core_defined = set()
    for o in objs:
        core_defined |= defined_of(os.path.join(directory, o))
    stray = []
    n_contract = set()
    for o in pure:
        for u in undefined_of(os.path.join(directory, o)) or []:
            if CORE_PATTERN.search(u):
                continue
            if u in COMPILER_HELPERS:
                continue
            if u.startswith("_phx_os_"):
                n_contract.add(u)          # counted BEFORE the defined-check: the backend defines these, and the
                continue                   # first version skipped them there and reported "0 contract functions"
            if u in core_defined:
                continue
            stray.append((o, u))
    for o, u in stray:
        bad += fail("K1", o, "the pure core leaves %s undefined: an OS service reached directly" % u)
    if not stray:
        print("K1  the pure core (%d objects) reaches the OS through %d phx_os_* functions and nothing else "
              "(+ the compiler's own helpers)" % (len(pure), len(n_contract)))

    # ---- K2: the backend's imports have proven provenance
    if backend is None:
        bad += fail("K2", directory, "backend_iokit.o is not in the build")
    else:
        live, why = live_imports(kernel_sdk)
        if live is None:
            bad += fail("K2", PINNED, "cannot measure the live kext's imports: %s" % why)
        else:
            live_set = set(live)
            note = "" if len(live) == LIVE_IMPORTED else " (recorded: %d -- the note in AGENTS.md wants updating)" % LIVE_IMPORTED
            print("K2  live kext import table: %d symbols%s" % (len(live), note))
            pending, unresolved = [], []
            for u in undefined_of(os.path.join(directory, backend)) or []:
                if CORE_PATTERN.search(u) or u in COMPILER_HELPERS or u in core_defined:
                    continue
                (pending if u not in live_set else []).append(u)
            for u in pending:
                if u in K2_JUSTIFIED:
                    print("     justified, not in the live kext: %s -- %s" % (u, K2_JUSTIFIED[u]))
                else:
                    unresolved.append(u)
            for u in unresolved:
                bad += fail("K2", backend, "%s is not imported by the live kext: no provenance as a loadable "
                                             "symbol. Use what the live kext uses, or justify it in K2_JUSTIFIED." % u)
            if not unresolved:
                print("     every other backend import is a symbol the live kext imports too")

    # ---- K4: frames
    worst, total = (0, "", ""), 0
    for o in objs:
        for fn, size in frames_of(os.path.join(directory, o)).items():
            total += 1
            if size > worst[0]:
                worst = (size, o, fn)
            if size > FRAME_CAP:
                bad += fail("K4", "%s:%s" % (o, fn), "stack frame %d B, cap %d" % (size, FRAME_CAP))
    print("K4  largest stack frame %d B in %s (%s); %d functions with a frame, cap %d"
          % (worst[0], worst[2], worst[1], total, FRAME_CAP))
    # ---- K5: every undefined external is exported by the LIVE kernel collection
    bad += audit_live_exports(image, undefined)

    if bad == 0:
        print("audit-kext: OK")
    return bad


def audit_bundle(bundle, kernel_sdk=None):
    """K1-K5 over the v2 KEXT BUNDLE: the image the EFI trial would install."""
    bad = 0
    bundle = os.path.abspath(bundle)
    image = os.path.join(bundle, "Contents", "MacOS", "PhxBringup")
    if not os.path.isfile(image):
        return fail("K1", image, "the bundle has no executable")
    # K3 first: the bundle's shape and its signature
    files = []
    for base, _dirs, names in os.walk(bundle):
        for n in names:
            full = os.path.join(base, n)
            files.append(os.path.relpath(full, bundle))
            if n.startswith("._") or n == ".DS_Store":
                bad += fail("K3", os.path.relpath(full, bundle), "a Finder/xattr droppings file inside the bundle")
    allowed = {"Contents/Info.plist", "Contents/MacOS/PhxBringup", "Contents/_CodeSignature/CodeResources"}
    extra = sorted(set(files) - allowed)
    for f in extra:
        bad += fail("K3", f, "not one of the three files a kext bundle may contain")
    missing = sorted(allowed - set(files))
    for f in missing:
        bad += fail("K3", f, "a required bundle file is missing")
    r = subprocess.run(["codesign", "--verify", "--deep", "--strict", bundle], capture_output=True, text=True)
    if r.returncode != 0:
        bad += fail("K3", bundle, "codesign --verify --deep --strict failed: %s" % r.stderr.strip()[:300])
    else:
        print("K3  bundle has exactly %d files, codesign --verify --deep --strict passes" % len(files))
    # K1: frames
    worst, total = (0, ""), 0
    for fn, size in frames_of(image).items():
        total += 1
        if size > worst[0]:
            worst = (size, fn)
        if size > FRAME_CAP:
            bad += fail("K1", fn, "stack frame %d B, cap %d" % (size, FRAME_CAP))
    print("K1  largest stack frame %d B (%s); %d functions with a frame, cap %d"
          % (worst[0], worst[1], total, FRAME_CAP))
    # K2: no C++ runtime / STL
    undefined = undefined_of(image) or []
    cpp = [u for u in undefined if CPP_RUNTIME.search(u)]
    for u in cpp:
        bad += fail("K2", image, "C++ runtime / STL symbol: %s" % u)
    if not cpp:
        print("K2  none of the %d imports is a C++ runtime or STL symbol" % len(undefined))
    # K4: the instruction-level invariants, read from the image and the sources
    dis = subprocess.run(["otool", "-tv", image], capture_output=True, text=True).stdout
    for insn, why in (("clflush", "zeroRange / PHX_OS_CACHE_WB_INV"), ("mfence", "cache write-back barrier")):
        if not re.search(r"\b%s\b" % insn, dis):
            bad += fail("K4", image, "%s is not in the image: %s" % (insn, why))
    strings = subprocess.run(["strings", "-a", image], capture_output=True, text=True).stdout
    if "phx_os_iokit: STUB" in strings:
        bad += fail("K4", image, "the image contains the STUB string: a primitive is not hooked")
    with open(os.path.join(CORE, "phx_vm.h"), "r", encoding="utf-8") as fh:
        vmh = fh.read()
    for policy, want in (("kLocalRw", "Mtype::M4"), ("kLocalRead", "Mtype::M4")):
        m = re.search(r"static constexpr PteFlags %s\s*\{([^}]*)\}" % policy, vmh)
        if not m or want not in m.group(1):
            bad += fail("K4", "core/phx_vm.h", "%s is not %s: a high-UMA PTE must not be non-coherent" % (policy, want))
    with open(os.path.join(CORE, "mm", "uma_pool.cpp"), "r", encoding="utf-8") as fh:
        if "PHX_OS_CACHE_WB_INV" not in fh.read():
            bad += fail("K4", "core/mm/uma_pool.cpp", "zeroRange does not end with PHX_OS_CACHE_WB_INV")
    print("K4  clflush + mfence in the image, no STUB string, high-UMA PTEs are M4 (never NC), "
          "zeroRange ends with PHX_OS_CACHE_WB_INV")
    # K5: every import exported by the live kernel collection, with the count and its delta
    bad += audit_live_exports(image, undefined)
    live = set(live_imports_names(kernel_sdk)) if kernel_sdk else set()
    if live:
        added = sorted(set(undefined) - live)
        removed = sorted(live - set(undefined))
        print("K5  %d imports (delta vs live 4A5DC6E3's %d: %+d)%s"
              % (len(undefined), LIVE_4A5DC6E3_IMPORTED, len(undefined) - LIVE_4A5DC6E3_IMPORTED,
                 "" if not added and not removed else " -- added: %s; dropped: %s" % (", ".join(added), ", ".join(removed))))
    else:
        print("K5  %d imports (the live kext records %d; no SDK given to diff names)" % (len(undefined), LIVE_IMPORTED))
    if bad == 0:
        print("audit-kext-bundle: OK")
    return bad


def live_imports_names(kernel_sdk):
    """The live kext's import names (the staged pinned build, the same measurement K2 uses)."""
    try:
        names, why = live_imports(kernel_sdk)
        return names or []
    except Exception:
        return []


LIVE_KC = "/System/Library/KernelCollections/BootKernelExtensions.kc"


def audit_live_exports(image, undefined):
    """K5: the symbols `image` imports must all be exported by the running kernel collection."""
    if not undefined:
        return 0
    if not os.path.isfile(LIVE_KC):
        return fail("K5", LIVE_KC, "the live kernel collection is not readable: the image's imports are NOT verified")
    r = subprocess.run(["nm", "-arch", "x86_64", "-g", LIVE_KC], capture_output=True, text=True)
    if r.returncode != 0:
        return fail("K5", LIVE_KC, "nm failed: %s" % r.stderr.strip()[:300])
    exported = set()
    for line in r.stdout.splitlines():
        f = line.split()
        if len(f) >= 3 and f[1] != "U":
            exported.add(f[2])
    missing = sorted(u for u in undefined if u not in exported)
    for u in missing:
        fail("K5", image, "undefined symbol not exported by the live kernel collection: %s" % u)
    if not missing:
        print("K5  all %d undefined symbols are exported by the live %s" % (len(undefined), os.path.basename(LIVE_KC)))
    return len(missing)


# Backend imports that the live kext does NOT import, used on purpose. A name goes in only with a reason, and every
# reason is printed on each run of --audit-kext, so an unproven import is never a silent one. Each of these is
# declared in a public KPI header (the header is named) but the live kext has never exercised it on this machine.
K2_JUSTIFIED = {
    # phx_os_mutex_sleep / phx_os_mutex_wake: a real wait on an event instead of the live kext's IOSleep(1)
    # polling. IOKit/IOLocks.h. (Not called by core/mm today; the contract carries them for the scheduler layer.)
    "_IOLockSleep_darwin14":        "phx_os_mutex_sleep -- IOKit/IOLocks.h IOLockSleep",
    "_IOLockWakeup_darwin14":       "phx_os_mutex_wake -- IOKit/IOLocks.h IOLockWakeup",
    "_IOLockSleepDeadline_darwin14": "phx_os_mutex_sleep with a timeout -- IOKit/IOLocks.h IOLockSleepDeadline",
    # phx_os_log: one bounded formatting of the caller's variadic arguments. libkern/libkern.h.
    "_vsnprintf":                    "phx_os_log formats into a 192-byte stack buffer -- libkern/libkern.h vsnprintf",
    # Item 265 P1: phx_os_log also mirrors every line to the unified log through the public <os/log.h> kext KPI
    # (OS_LOG_DEFAULT + the _os_log_internal varargs entry). The live kext only called IOLog, which is not
    # persisted on this machine; the kernel collection exports both symbols (verified by K5).
    "_os_log_default":               "phx_os_log unified-log mirror -- <os/log.h> KPI",
    "_os_log_internal":              "phx_os_log unified-log mirror -- <os/log.h> KPI",
}

def self_test():
    """The frame reader against objects whose answers are known, at -O0 and at -Os (the kernel's level):
      * a 4096-byte array gives a frame in [4096, 4096 + 64), a 16-byte array one in [16, 16 + 64);
      * a function whose BODY holds `movl $0xfffffdff, %eax` after a call reads no more than a small frame (a bit
        mask is not a frame) -- the decoy that made the first reader report 4 GB for classifyWindows."""
    import tempfile
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        src, obj = os.path.join(tmp, "probe.c"), os.path.join(tmp, "probe.o")
        with open(src, "w") as fh:
            fh.write("void fill(void *p, unsigned long n);\n"
                     "int opaque(int);\n"
                     "void big(char *out){ char b[4096]; fill(b, sizeof b); out[0] = b[1]; }\n"
                     "void small(char *out){ char b[16]; fill(b, sizeof b); out[0] = b[1]; }\n"
                     "int decoy(int x){ x = opaque(x); return (x & ~513) + 1; }\n")
        for level in ("-O0", "-Os"):
            subprocess.run(["clang", "-arch", "x86_64", level, "-c", src, "-o", obj], check=True)
            frames = frames_of(obj)
            for fn_name, array in (("_big", 4096), ("_small", 16)):
                got = frames.get(fn_name)
                if got is None or not (array <= got < array + 64):
                    bad += fail("self-test", level + " " + fn_name, "read %r, expected %d..%d" % (got, array, array + 63))
            got = frames.get("_decoy")
            if got is not None and got > 64:
                bad += fail("self-test", level + " _decoy", "read %r from a body instruction: not a frame" % got)
    if bad == 0:
        print("self-test: OK (prologue frames read at -O0 and -Os; a body-wide constant is not taken for one)")
    return bad


PINNED_CLASS = "IOAccelPhxNativeClient"
PINNED_SLICES = {
    # name: (class, (functions...)). The pinned functions are sliced as members of a test-side stand-in class of the
    # same shape, so the test compiles the live code itself over fake hardware.
    # the BO code of the pinned parity test (test_pinned_parity)
    "": (PINNED_CLASS, ("doBoCreate", "doBoFree", "doGemVa")),
    # the ring scheduler of gate G6 (test_submit_golden): the queue code and the packets, verbatim
    "sched": ("PhxBringup", ("adoptQueue", "ringPut", "queueFence", "gpuRetired", "retireQueueLocked", "gpuSubmit",
                            "hangCheck", "killWaves")),
}


def function_body(lines, name, cls):
    """The lines of `cls::name`, from its signature to its closing brace (brace depth, the same as the BO slice)."""
    start = next(i for i, l in enumerate(lines) if l.startswith("%s %s::%s(" % (RETURN_OF[name], cls, name)))
    depth, end = 0, None
    for i in range(start, len(lines)):
        depth += lines[i].count("{") - lines[i].count("}")
        if depth == 0 and i > start:
            end = i
            break
    if end is None:
        return None
    return lines[start:end + 1]


# return type of each sliced function (the signature's first token): what tells one definition from its declaration
RETURN_OF = {
    "doBoCreate": "IOReturn", "doBoFree": "IOReturn", "doGemVa": "IOReturn",
    "adoptQueue": "IOReturn", "ringPut": "void", "queueFence": "uint64_t", "gpuRetired": "uint64_t",
    "retireQueueLocked": "void", "gpuSubmit": "IOReturn", "hangCheck": "void", "killWaves": "void",
}


def write_pinned_slice(path, which=""):
    """G6's input. Refuses to write anything if PhxBringup.cpp is not the pinned file: parity with "some driver"
    is not parity with the live one."""
    cls, funcs = PINNED_SLICES[which]
    with open(PINNED, "rb") as fh:
        raw = fh.read()
    digest = hashlib.sha256(raw).hexdigest()
    if digest != PINNED_SHA256:
        return fail("G6", PINNED, "not the pinned driver (sha256 %s, expected %s)" % (digest, PINNED_SHA256))
    sys.path.insert(0, os.path.join(ROOT, "tools"))
    import build34_uma_stage as stage
    lines = stage.stage_driver(raw).decode("utf-8").split("\n")
    out = ["// GENERATED from the UMA-staged PhxBringup.cpp (pinned SHA-256 %s...): %s, verbatim." %
           (PINNED_SHA256[:16], " / ".join(funcs)),
           "// Do not edit: tools/check_core_arch.py --write-pinned-slice regenerates it.", ""]
    for name in funcs:
        body = function_body(lines, name, cls)
        if body is None:
            return fail("G6", PINNED, "cannot find the end of %s" % name)
        if cls == PINNED_CLASS:
            out += [l.replace(cls + "::", "PinnedClient::") for l in body]
        else:
            out += [l.replace(cls + "::", "PinnedDev::") for l in body]
        out.append("")   # a blank line after every function, the last one included: the BO slice's byte layout
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(out))
    return 0


def main():
    ap = argparse.ArgumentParser(description="Gate G1 for src/phxbringup/core")
    ap.add_argument("--scan-only", action="store_true", help="R1-R5 only")
    ap.add_argument("--compile-only", action="store_true", help="R7-R8 only")
    ap.add_argument("--kernel-sdk", default=None,
                    help="kernel SDK directory (default: $KERNEL_SDK, else ~/NootedRed/MacKernelSDK)")
    ap.add_argument("--audit-kext", metavar="DIR", default=None,
                    help="G4: audit a linked core kext image and its objects in DIR (K1-K3)")
    ap.add_argument("--audit-kext-bundle", metavar="PATH", default=None,
                    help="G4: audit a v2 PhxBringup.kext bundle (K1-K5)")
    ap.add_argument("--write-pinned-slice", metavar="PATH", default=None,
                    help="G6: write the pinned driver's doBoCreate / doBoFree / doGemVa to PATH (the parity input)")
    ap.add_argument("--slice", default="", choices=sorted(PINNED_SLICES), help="which pinned slice --write-pinned-slice writes")
    ap.add_argument("--self-test", action="store_true",
                    help="prove the gate catches what it claims to (the frame reader, on a known probe)")
    args = ap.parse_args()
    if args.write_pinned_slice:
        return write_pinned_slice(args.write_pinned_slice, args.slice)
    if args.self_test:
        return self_test()
    if args.audit_kext:
        return 1 if audit_kext(args.audit_kext, args.kernel_sdk) else 0
    if args.audit_kext_bundle:
        return 1 if audit_bundle(args.audit_kext_bundle, args.kernel_sdk) else 0
    bad = 0
    if not args.compile_only:
        bad += scan()
    if not args.scan_only:
        bad += compile_half(args.kernel_sdk)
    if bad == 0:
        print("check_core_arch: OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
