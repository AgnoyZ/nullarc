#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Transitive link-graph & runtime image closure auditor for Native Metal.

Reconstructs the Mach-O load-dependency closure from `dyld_info -linked_dylibs`
and `dyld_info -load_commands` over one or more root binaries (or a pre-collected
node set), preserving every load edge class (plain, weak-link, re-export, upward,
delay-init) and cycle-safe shortest paths.

Deterministic missing-node policy (fail-closed, never fakes readability):
  * Every unreadable node is probed with `dyld_info -uuid` and `os.path.exists`.
  * An unreadable node is classified as `unreadable_system_weak_absent` ONLY if:
      1. Its path is under /System/Library/ or /usr/lib/,
      2. It matches zero forbidden project tokens,
      3. It does not exist on disk and is absent from dyld shared cache,
      4. It is not a root, and
      5. Every reachable parent referencing it is an Apple OS system path
         (/System/Library/ or /usr/lib/) linked strictly via `weak-link`
         (LC_LOAD_WEAK_DYLIB).
  * Every other missing/unreadable node (non-system path, project parent edge,
    strong/re-export/upward edge, root, or forbidden token) is classified as
    `unreadable_blocking` and fails closed (`ok=False`).
  * Both `strict_closure_complete` (zero missing nodes of any kind) and
    `project_controllable_closure_complete` (zero blocking missing nodes) are
    reported explicitly.

Objective OS llvm-named attribution (never a blind allowlist):
  * Any reachable system image whose name contains `llvm` (e.g., Apple
    `libllvm-flatbuffers.dylib`) is inspected via `dyld_info -uuid/-exports/-imports`
    to verify its actual exported symbols (e.g. `flatbuffers::` vs `llvm` symbols)
    and shortest load paths from each root.

CPU-only, read-only tool: never opens a GPU/IOKit device, never mutates system
paths, and never loads target libraries during static graph inspection.
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import pathlib
import re
import subprocess
import sys
from typing import Any

FORBIDDEN_PROJECT_SUBSTR: tuple[str, ...] = (
    "libLLVM",
    "libvulkan",
    "libnvmtl_translate",
    "libnvk",
    "Turnip",
    "turnip",
    "RADV",
    "radv",
    "radeon",
    "air-opt",
    "metal2vulkan",
)

SYSTEM_PATH_PREFIXES: tuple[str, ...] = (
    "/System/Library/",
    "/usr/lib/",
)


def is_system_path(path: str) -> bool:
    return path.startswith(SYSTEM_PATH_PREFIXES)


def run_argv(
    argv: list[str],
    *,
    timeout: int = 300,
    env: dict[str, str] | None = None,
) -> tuple[int, str, str]:
    p = subprocess.run(
        ["nice", "-n", "15"] + [str(a) for a in argv],
        capture_output=True,
        env=env,
        timeout=timeout,
    )
    return p.returncode, p.stdout.decode("latin-1"), p.stderr.decode("latin-1")


def parse_linked_dylibs(text: str) -> dict[str, dict[str, Any]]:
    """Parse `dyld_info -linked_dylibs` (one or many images)."""
    graph: dict[str, dict[str, Any]] = {}
    cur: str | None = None
    insec = False
    for line in text.splitlines():
        m = re.match(r"^(.+) \[([^]]+)\]:\s*$", line)
        if m:
            cur, arch = m.group(1), m.group(2)
            node = graph.setdefault(cur, {"archs": set(), "edges": []})
            node["archs"].add(arch)
            insec = False
            continue
        if line.strip() == "-linked_dylibs:":
            insec = True
            continue
        if insec:
            if not line.startswith("    "):
                insec = False
                continue
            s = line.strip()
            if not s or s.startswith("attributes"):
                continue
            m2 = re.match(r"^((?:\S+\s+)*?)((?:/|@)\S+)\s*$", s)
            if not m2:
                continue
            attrs = tuple(sorted(m2.group(1).split()))
            dep = m2.group(2)
            if cur is not None:
                node = graph.setdefault(cur, {"archs": set(), "edges": []})
                node["edges"].append((attrs, dep))
    return graph


def normalize_graph(
    raw: dict[str, dict[str, Any]],
    all_nodes: set[str] | list[str],
) -> dict[str, dict[str, Any]]:
    out: dict[str, dict[str, Any]] = {}
    for path, node in raw.items():
        seen: dict[str, set[str]] = {}
        for attrs, dep in node["edges"]:
            if dep == path:
                continue
            seen.setdefault(dep, set()).update(attrs)
        out[path] = {
            "archs": sorted(node["archs"]),
            "edges": sorted((tuple(sorted(a)), d) for d, a in seen.items()),
        }
    for n in all_nodes:
        out.setdefault(n, {"archs": [], "edges": []})
    return out


def probe_node_unreadable(path: str) -> dict[str, Any]:
    rc_u, out_u, err_u = run_argv(["dyld_info", "-uuid", path], timeout=60)
    rc_l, out_l, err_l = run_argv(["dyld_info", "-linked_dylibs", path], timeout=60)
    return {
        "path": path,
        "on_disk": os.path.exists(path),
        "uuid_rc": rc_u,
        "uuid_stdout": out_u.strip()[:200],
        "uuid_stderr": err_u.strip()[:240],
        "linked_rc": rc_l,
        "linked_stderr": err_l.strip()[:240],
        "stdout_has_section": bool(out_l.strip()),
    }


def discover_closure(
    roots: list[str],
    *,
    seed_nodes: set[str] | None = None,
    batch_size: int = 128,
) -> tuple[dict[str, dict[str, Any]], list[dict[str, Any]], int, str]:
    """Iteratively discover the full transitive closure via `dyld_info -linked_dylibs`."""
    queue: set[str] = set(roots)
    if seed_nodes:
        queue.update(seed_nodes)
    queried: set[str] = set()
    raw_all: dict[str, dict[str, Any]] = {}
    missing_paths: set[str] = set()
    last_rc = 0
    stderr_samples: list[str] = []

    while True:
        todo = sorted(queue - queried)
        if not todo:
            break
        for i in range(0, len(todo), batch_size):
            chunk = todo[i : i + batch_size]
            queried.update(chunk)
            rc, out, err = run_argv(["dyld_info", "-linked_dylibs"] + chunk, timeout=600)
            last_rc = rc
            if err.strip() and len(stderr_samples) < 8:
                stderr_samples.append(err.strip()[:400])
            parsed = parse_linked_dylibs(out)
            for path, info in parsed.items():
                dst = raw_all.setdefault(path, {"archs": set(), "edges": []})
                dst["archs"].update(info["archs"])
                dst["edges"].extend(info["edges"])
                for _, dep in info["edges"]:
                    if dep not in queried:
                        queue.add(dep)
            for n in chunk:
                if n not in parsed:
                    missing_paths.add(n)

    missing_details = [probe_node_unreadable(p) for p in sorted(missing_paths)]
    graph = normalize_graph(raw_all, queried)
    return graph, missing_details, last_rc, "\n".join(stderr_samples)[:1000]


def reachable_and_cycles(
    graph: dict[str, dict[str, Any]],
    roots: list[str],
) -> dict[str, Any]:
    """Cycle-safe BFS reachability + Tarjan SCC detection over all edge classes."""
    seen: set[str] = set()
    q = collections.deque(roots)
    while q:
        u = q.popleft()
        if u in seen:
            continue
        seen.add(u)
        for _attrs, v in graph.get(u, {}).get("edges", []):
            if v not in seen:
                q.append(v)

    index: dict[str, int] = {}
    low: dict[str, int] = {}
    stack: list[str] = []
    onstack: set[str] = set()
    cycles: list[list[str]] = []
    counter = [0]

    def strong(v: str) -> None:
        index[v] = low[v] = counter[0]
        counter[0] += 1
        stack.append(v)
        onstack.add(v)
        for _attrs, w in graph.get(v, {}).get("edges", []):
            if w not in seen:
                continue
            if w not in index:
                strong(w)
                low[v] = min(low[v], low[w])
            elif w in onstack:
                low[v] = min(low[v], index[w])
        if low[v] == index[v]:
            comp: list[str] = []
            while True:
                w = stack.pop()
                onstack.discard(w)
                comp.append(w)
                if w == v:
                    break
            if len(comp) > 1:
                cycles.append(sorted(comp))
            elif len(comp) == 1:
                u = comp[0]
                if any(dep == u for _a, dep in graph.get(u, {}).get("edges", [])):
                    cycles.append(comp)

    for v in sorted(seen):
        if v not in index:
            strong(v)
    return {"reached": seen, "cycles": cycles}


def shortest_paths(
    graph: dict[str, dict[str, Any]],
    root: str,
    target: str,
    max_paths: int = 64,
) -> dict[str, Any] | None:
    if root == target:
        return {
            "distance": 0,
            "path_count": 1,
            "paths": [{"nodes": [root], "edges": []}],
            "truncated": False,
        }
    dist: dict[str, int] = {root: 0}
    q = collections.deque([root])
    rev: dict[str, list[tuple[str, tuple[str, ...]]]] = collections.defaultdict(list)
    for u, node in graph.items():
        for attrs, v in node.get("edges", []):
            rev[v].append((u, tuple(attrs)))
    while q:
        u = q.popleft()
        for _attrs, v in graph.get(u, {}).get("edges", []):
            if v not in dist:
                dist[v] = dist[u] + 1
                q.append(v)
    if target not in dist:
        return None

    ways: dict[str, int] = {root: 1}
    for d in range(dist[target]):
        for u, du in dist.items():
            if du == d:
                for _attrs, v in graph.get(u, {}).get("edges", []):
                    if dist.get(v) == d + 1:
                        ways[v] = ways.get(v, 0) + ways[u]

    paths: list[dict[str, Any]] = []
    truncated = False

    def rec(u: str, acc: list[tuple[str, str, tuple[str, ...]]]) -> None:
        nonlocal truncated
        if len(paths) >= max_paths:
            truncated = True
            return
        if u == root:
            edges = list(reversed(acc))
            nodes = [root] + [v for (_, v, _) in edges]
            paths.append(
                {
                    "nodes": nodes,
                    "edges": [
                        {"from": a, "to": b, "attrs": list(at)}
                        for (a, b, at) in edges
                    ],
                }
            )
            return
        for u2, attrs in rev.get(u, []):
            if dist.get(u2) == dist[u] - 1:
                rec(u2, acc + [(u2, u, attrs)])

    rec(target, [])
    return {
        "distance": dist[target],
        "path_count": ways.get(target, 0),
        "paths": paths,
        "truncated": truncated,
    }


def categorize_paths(paths: set[str] | list[str]) -> dict[str, list[str]]:
    forbidden = sorted(
        p for p in paths if any(tok in p for tok in FORBIDDEN_PROJECT_SUBSTR)
    )
    os_llvm = sorted(p for p in paths if "llvm" in p.lower() and is_system_path(p))
    exact_libllvm = sorted(p for p in paths if "libLLVM" in p)
    return {
        "forbidden_project_tokens": forbidden,
        "os_llvm_named_system": os_llvm,
        "exact_libLLVM_paths": exact_libllvm,
    }


def classify_missing_nodes(
    graph: dict[str, dict[str, Any]],
    roots: list[str],
    reached: set[str],
    missing_details: list[dict[str, Any]],
    *,
    verify_parent_load_commands: bool = False,
) -> dict[str, Any]:
    """Deterministically separate absent OS weak-linked nodes from blocking gaps."""
    root_set = set(roots)
    incoming: dict[str, list[dict[str, Any]]] = collections.defaultdict(list)
    for u in sorted(reached):
        for attrs, v in graph.get(u, {}).get("edges", []):
            incoming[v].append({"parent": u, "attrs": list(attrs)})

    system_weak_absent: list[dict[str, Any]] = []
    blocking: list[dict[str, Any]] = []

    lc_cache: dict[str, str] = {}

    for item in missing_details:
        path = item["path"]
        if path not in reached and path not in root_set:
            continue
        inc = incoming.get(path, [])
        reasons: list[str] = []

        if path in root_set:
            reasons.append("missing_root")
        if not is_system_path(path):
            reasons.append("non_system_path")
        if any(tok in path for tok in FORBIDDEN_PROJECT_SUBSTR):
            reasons.append("matches_forbidden_token")
        if item.get("on_disk"):
            reasons.append("exists_on_disk_but_unreadable")
        if not inc:
            reasons.append("no_reachable_parent")
        else:
            for edge in inc:
                if not is_system_path(edge["parent"]):
                    reasons.append(f"non_system_parent:{edge['parent']}")
                if "weak-link" not in edge["attrs"]:
                    reasons.append(f"non_weak_edge_from:{edge['parent']}")

        lc_verified: list[dict[str, Any]] = []
        if not reasons and verify_parent_load_commands:
            for edge in inc:
                par = edge["parent"]
                if par not in lc_cache:
                    rc_lc, out_lc, _ = run_argv(["dyld_info", "-load_commands", par], timeout=60)
                    lc_cache[par] = out_lc if rc_lc == 0 else ""
                text = lc_cache[par]
                lines = text.splitlines()
                found_weak_lc = False
                for idx, line in enumerate(lines):
                    if path in line:
                        window = "\n".join(lines[max(0, idx - 3) : idx + 2])
                        if "LC_LOAD_WEAK_DYLIB" in window:
                            found_weak_lc = True
                            break
                lc_verified.append(
                    {"parent": par, "lc_load_weak_dylib_confirmed": found_weak_lc}
                )
                if not found_weak_lc:
                    reasons.append(f"load_command_not_weak_from:{par}")

        rec = dict(item)
        rec["incoming_edges"] = inc
        if lc_verified:
            rec["load_command_verification"] = lc_verified
        if not reasons:
            rec["classification"] = "unreadable_system_weak_absent"
            system_weak_absent.append(rec)
        else:
            rec["classification"] = "unreadable_blocking"
            rec["blocking_reasons"] = sorted(set(reasons))
            blocking.append(rec)

    return {
        "unreadable_system_weak_absent": system_weak_absent,
        "unreadable_blocking": blocking,
    }


def inspect_os_llvm_system_image(path: str) -> dict[str, Any]:
    """Objective dyld_info inspection of an OS-level llvm-named system image."""
    rc_u, out_u, err_u = run_argv(["dyld_info", "-uuid", "-platform", path], timeout=60)
    rc_e, out_e, err_e = run_argv(["dyld_info", "-exports", path], timeout=60)
    rc_i, out_i, err_i = run_argv(["dyld_info", "-imports", path], timeout=60)

    uuid_m = re.search(
        r"\b([0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12})\b",
        out_u,
    )
    exports: list[str] = []
    for line in out_e.splitlines():
        m = re.match(r"^\s+0x[0-9A-Fa-f]+\s+(\S+)", line)
        if m:
            exports.append(m.group(1))
    flatbuffers_exports = [s for s in exports if "flatbuffers" in s.lower()]
    llvm_named_exports = [s for s in exports if "llvm" in s.lower()]

    import_providers: collections.Counter[str] = collections.Counter()
    for line in out_i.splitlines():
        m = re.search(r"\(from ([^)]+)\)", line)
        if m:
            import_providers[m.group(1)] += 1

    return {
        "path": path,
        "on_disk": os.path.exists(path),
        "uuid": uuid_m.group(1) if uuid_m else None,
        "uuid_rc": rc_u,
        "exports_rc": rc_e,
        "imports_rc": rc_i,
        "export_count": len(exports),
        "flatbuffers_export_count": len(flatbuffers_exports),
        "llvm_named_export_count": len(llvm_named_exports),
        "llvm_named_exports_sample": llvm_named_exports[:10],
        "import_providers": dict(sorted(import_providers.items())),
        "stderr": (err_u + err_e + err_i).strip()[:300],
    }


def evaluate_graph_offline(
    graph: dict[str, dict[str, Any]],
    roots: list[str],
    missing_nodes: list[dict[str, Any]] | list[str] = (),
    *,
    targets: list[str] = (),
    verify_parent_load_commands: bool = False,
    inspect_os_llvm: bool = False,
    fail_on_incomplete: bool = False,
) -> dict[str, Any]:
    """Pure evaluation core (used by both real dyld_info runs and synthetic tests)."""
    missing_details: list[dict[str, Any]] = []
    for m in missing_nodes:
        if isinstance(m, str):
            missing_details.append({"path": m, "on_disk": False})
        else:
            missing_details.append(dict(m))

    rcyc = reachable_and_cycles(graph, roots)
    reached: set[str] = rcyc["reached"]
    cat = categorize_paths(reached)
    classified = classify_missing_nodes(
        graph,
        roots,
        reached,
        missing_details,
        verify_parent_load_commands=verify_parent_load_commands,
    )

    missing_set = {m["path"] for m in missing_details}
    missing_reached = sorted(missing_set & reached)
    strict_complete = not missing_reached and not missing_details
    proj_complete = len(classified["unreadable_blocking"]) == 0

    os_llvm_details: list[dict[str, Any]] = []
    os_llvm_has_llvm_exports = False
    if inspect_os_llvm:
        for p in cat["os_llvm_named_system"]:
            info = inspect_os_llvm_system_image(p)
            os_llvm_details.append(info)
            if info["llvm_named_export_count"] > 0:
                os_llvm_has_llvm_exports = True

    shortest: dict[str, dict[str, Any]] = {}
    for t in targets:
        shortest[t] = {
            r: (
                {
                    "distance": sp["distance"],
                    "path_count": sp["path_count"],
                    "sample_path": sp["paths"][0]["nodes"] if sp["paths"] else [],
                }
                if (sp := shortest_paths(graph, r, t)) is not None
                else None
            )
            for r in roots
        }

    edge_classes = dict(
        collections.Counter(
            "+".join(a) if a else "plain"
            for u in reached
            for a, _ in graph.get(u, {}).get("edges", [])
        )
    )

    ok = (
        not cat["forbidden_project_tokens"]
        and not os_llvm_has_llvm_exports
        and proj_complete
        and (strict_complete if fail_on_incomplete else True)
    )

    return {
        "schema": "nullarc-transitive-graph/2",
        "roots": list(roots),
        "reachable_count": len(reached),
        "edge_classes": edge_classes,
        "cycle_scc_count": len(rcyc["cycles"]),
        "reachable": cat,
        "os_llvm_details": os_llvm_details,
        "missing_reached": missing_reached,
        "unreadable_system_weak_absent": classified["unreadable_system_weak_absent"],
        "unreadable_blocking": classified["unreadable_blocking"],
        "strict_closure_complete": strict_complete,
        "project_controllable_closure_complete": proj_complete,
        "shortest_distances": shortest,
        "ok": ok,
    }


def parse_dyld_print_libraries(text: str) -> dict[str, Any]:
    """Parse raw `DYLD_PRINT_LIBRARIES=1` stderr output."""
    loaded_order: list[str] = []
    loaded_set: set[str] = set()
    delayed_count = 0
    uuids: dict[str, str] = {}

    for line in text.splitlines():
        if "move loaded to delayed" in line:
            delayed_count += 1
        m = re.search(r"dyld\[\d+\]:\s+<([0-9A-Fa-f-]+)>\s+(/\S+)", line)
        if m:
            u, p = m.group(1).upper(), m.group(2)
            uuids[p] = u
            if p not in loaded_set:
                loaded_set.add(p)
                loaded_order.append(p)
            continue
        m2 = re.search(r"dyld:\s+loaded:\s+(?:<([0-9A-Fa-f-]+)>\s+)?(/\S+)", line)
        if m2:
            u, p = (m2.group(1) or "").upper(), m2.group(2)
            if u:
                uuids[p] = u
            if p not in loaded_set:
                loaded_set.add(p)
                loaded_order.append(p)

    cat = categorize_paths(loaded_set)
    return {
        "unique_image_count": len(loaded_set),
        "delayed_marker_count": delayed_count,
        "images": sorted(loaded_set),
        "loaded_order_head": loaded_order[:25],
        "uuids": uuids,
        "categorized": cat,
    }


def diff_runtime_logs(
    probe_text: str,
    control_text: str,
    *,
    allowed_project_images: set[str] | None = None,
) -> dict[str, Any]:
    """Diff a probe DYLD_PRINT_LIBRARIES log against a minimal libSystem control."""
    probe = parse_dyld_print_libraries(probe_text)
    ctrl = parse_dyld_print_libraries(control_text)
    p_set = set(probe["images"])
    c_set = set(ctrl["images"])
    only_in_probe = sorted(p_set - c_set)
    only_in_control = sorted(c_set - p_set)
    allowed = allowed_project_images or set()
    unexpected_non_system_in_probe = sorted(
        p for p in only_in_probe if not is_system_path(p) and p not in allowed
    )
    return {
        "schema": "nullarc-dyld-runtime-diff/1",
        "probe_unique_images": probe["unique_image_count"],
        "control_unique_images": ctrl["unique_image_count"],
        "intersection_count": len(p_set & c_set),
        "only_in_probe": only_in_probe,
        "only_in_control": only_in_control,
        "unexpected_non_system_in_probe": unexpected_non_system_in_probe,
        "probe_forbidden_project_tokens": probe["categorized"]["forbidden_project_tokens"],
        "control_forbidden_project_tokens": ctrl["categorized"]["forbidden_project_tokens"],
        "probe_os_llvm_named_system": probe["categorized"]["os_llvm_named_system"],
        "control_os_llvm_named_system": ctrl["categorized"]["os_llvm_named_system"],
        "os_llvm_identical_to_control": (
            probe["categorized"]["os_llvm_named_system"]
            == ctrl["categorized"]["os_llvm_named_system"]
        ),
        "ok": (
            not probe["categorized"]["forbidden_project_tokens"]
            and not unexpected_non_system_in_probe
        ),
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Transitive link-graph & runtime image closure auditor"
    )
    ap.add_argument(
        "--root",
        action="append",
        default=[],
        help="Root Mach-O binary/dylib/bundle path to audit (repeatable)",
    )
    ap.add_argument(
        "--nodes-json",
        default="",
        help="Optional JSON file containing pre-collected node list or transitive_closure.dependencies",
    )
    ap.add_argument(
        "--target",
        action="append",
        default=[
            "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libllvm-flatbuffers.dylib"
        ],
        help="Target path(s) for shortest-path reporting",
    )
    ap.add_argument(
        "--fail-on-incomplete",
        action="store_true",
        help="Fail even when all unreadable nodes are OS weak-linked absent nodes",
    )
    ap.add_argument(
        "--diff-runtime",
        nargs=2,
        metavar=("PROBE_LOG", "CONTROL_LOG"),
        help="Diff two raw DYLD_PRINT_LIBRARIES=1 logs instead of running static graph audit",
    )
    ap.add_argument(
        "--allow-project-image",
        action="append",
        default=[],
        help="Expected project binary/dylib paths allowed in --diff-runtime probe log",
    )
    ap.add_argument("--format", choices=("json", "text"), default="json")
    args = ap.parse_args(argv)

    if args.diff_runtime:
        probe_text = pathlib.Path(args.diff_runtime[0]).read_text(
            encoding="latin-1"
        )
        ctrl_text = pathlib.Path(args.diff_runtime[1]).read_text(
            encoding="latin-1"
        )
        doc = diff_runtime_logs(
            probe_text,
            ctrl_text,
            allowed_project_images=set(args.allow_project_image),
        )
        if args.format == "json":
            print(json.dumps(doc, indent=2, sort_keys=True))
        else:
            print(
                f"runtime_diff: ok={doc['ok']} probe={doc['probe_unique_images']} "
                f"control={doc['control_unique_images']} "
                f"intersection={doc['intersection_count']} "
                f"only_in_probe={len(doc['only_in_probe'])} "
                f"forbidden={doc['probe_forbidden_project_tokens']}"
            )
        return 0 if doc["ok"] else 1

    seed: set[str] = set()
    if args.nodes_json:
        j = json.loads(pathlib.Path(args.nodes_json).read_text(encoding="utf-8"))
        if isinstance(j, list):
            seed.update(j)
        else:
            seed.update(j.get("transitive_closure", {}).get("dependencies", []))
            seed.update(j.get("dependencies", []))

    roots = list(args.root)
    if not roots and not seed:
        ap.error("provide at least one --root or --nodes-json")

    graph, missing_details, rc, stderr = discover_closure(roots, seed_nodes=seed)
    doc = evaluate_graph_offline(
        graph,
        roots if roots else sorted(seed),
        missing_details,
        targets=args.target,
        verify_parent_load_commands=True,
        inspect_os_llvm=True,
        fail_on_incomplete=args.fail_on_incomplete,
    )
    doc["nodes_discovered"] = len(graph)
    doc["nodes_parsed"] = len(graph) - len(missing_details)
    doc["missing_total"] = len(missing_details)
    doc["dyld_info_rc"] = rc
    doc["dyld_info_stderr"] = stderr

    if args.format == "json":
        print(json.dumps(doc, indent=2, sort_keys=True))
    else:
        print(
            f"transitive_audit: ok={doc['ok']} discovered={doc['nodes_discovered']} "
            f"reachable={doc['reachable_count']} "
            f"forbidden={doc['reachable']['forbidden_project_tokens']} "
            f"os_llvm={doc['reachable']['os_llvm_named_system']} "
            f"weak_absent={len(doc['unreadable_system_weak_absent'])} "
            f"blocking_missing={len(doc['unreadable_blocking'])} "
            f"strict_complete={doc['strict_closure_complete']} "
            f"project_complete={doc['project_controllable_closure_complete']}"
        )
    return 0 if doc["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
