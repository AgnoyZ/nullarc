#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Read-only P12-1 WindowServer 120 Hz `sample` A/B report generator.

Parses two macOS ``sample WindowServer <sec> -file <path>`` text dumps
(baseline ``NVMTL_WS_HOTPATH_OPT=0`` vs candidate ``NVMTL_WS_HOTPATH_OPT=1``)
and emits a structured JSON + Markdown A/B report focused on the Wave 7A
hot-path symbols:

  * IOSurface texture import / backing keep
    (``newTextureWithDescriptor:iosurface:plane:``, ``nvmtl_surface_keep``)
  * Render-encoder shadow-state calls and elision
    (``setRenderPipelineState:``, ``setViewport:``, ``setScissorRect:``,
    ``setFragmentTexture:atIndex:``, ``nvmtl_ws_enc_*`` ...)
  * Sampler descriptor fast-key lookup
    (``newSamplerStateWithDescriptor:``, ``nvmtl_ws_sampler_*``)
  * ``NVMTL_WS_HOTPATH_OPT`` module helpers (``nvmtl_ws_hotpath_*``)

Capture commands (run manually, owner-approved, outside this script):

    sudo sample WindowServer 10 -file /tmp/wave7_ws_hotpath_off.sample.txt
    sudo sample WindowServer 10 -file /tmp/wave7_ws_hotpath_on.sample.txt
    python3 -B tools/bench/p12_ws_hotpath_ab.py \
        --baseline /tmp/wave7_ws_hotpath_off.sample.txt \
        --candidate /tmp/wave7_ws_hotpath_on.sample.txt \
        --json-out /tmp/p12_ws_hotpath_ab.json \
        --md-out /tmp/p12_ws_hotpath_ab.md

This helper itself is strictly read-only: it never invokes ``sample``, sysctl,
IOKit, or any other external command, and never mutates system state. It only
reads the two supplied dump files and optionally writes the report files named
by ``--json-out`` / ``--md-out``. Pass ``--offline-fixture`` to run the parser
and report end-to-end against deterministic built-in synthetic dumps (100%
offline, zero host reads).
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import pathlib
import re
import sys
from typing import Any, Iterable, Sequence

SCHEMA_VERSION = "nullarc-p12-ws-hotpath-ab/1"

# Ordered: a symbol matching multiple groups is attributed to the first group
# for the de-duplicated overall hot-path total, while per-group reports still
# list every matching symbol.
HOTPATH_GROUPS: tuple[tuple[str, str, tuple[str, ...]], ...] = (
    (
        "surface_texture_import",
        "IOSurface texture import & backing keep",
        (
            "newTextureWithDescriptor:iosurface:plane:",
            "nvmtl_surface_keep",
            "nvmtl_surface_cache",
            "nvmtl_ws_surf_",
        ),
    ),
    (
        "render_encoder_state",
        "Render encoder state calls & elision",
        (
            "setRenderPipelineState:",
            "setViewport:",
            "setScissorRect:",
            "setCullMode:",
            "setFrontFacingWinding:",
            "setVertexBuffer:offset:atIndex:",
            "setFragmentBuffer:offset:atIndex:",
            "setVertexTexture:atIndex:",
            "setFragmentTexture:atIndex:",
            "setVertexSamplerState:atIndex:",
            "setFragmentSamplerState:atIndex:",
            "setVertexBytes:length:atIndex:",
            "setFragmentBytes:length:atIndex:",
            "nvmtl_ws_enc_",
        ),
    ),
    (
        "sampler_lookup",
        "Sampler descriptor fast-key lookup",
        (
            "newSamplerStateWithDescriptor:",
            "nvmtl_ws_sampler_",
        ),
    ),
    (
        "hotpath_module",
        "NVMTL_WS_HOTPATH_OPT module helpers",
        (
            "nvmtl_ws_hotpath",
            "nvmtl_ws_default_enc_pool",
            "nvmtl_ws_enc_pool_",
            "nvmtl_ws_scratch",
        ),
    ),
)

# macOS `sample` renders the call-graph tree with `+`, `!`, `:`, and `|`
# glyphs (e.g. `+ ! : | 1695 CGXUpdateDisplay ...`). Every glyph is valid
# tree-art; omitting `:` drops the majority of nested frames on real dumps.
_FRAME_LINE_RE = re.compile(
    r"^(?P<prefix>\s*(?:[+!:|]\s*)*)(?P<count>\d+)\s+(?P<rest>.+?)\s*$"
)
_FRAME_TAIL_RE = re.compile(
    r"^(?P<symbol>.*?)\s+\(in (?P<binary>[^)]+)\)"
    r"(?:\s+load address 0x[0-9a-fA-F]+)?"
    r"(?:\s*\+\s*(?:0x[0-9a-fA-F]+|\d+))?(?:\s+\[0x[0-9a-fA-F]+\])?\s*$"
)
_ADDR_RE = re.compile(r"\s*\[0x[0-9a-fA-F]+\]\s*$")
_DURATION_RE = re.compile(
    r"(?:for|duration)[:\s]+(\d+(?:\.\d+)?)\s*(?:seconds?|s)\b", re.IGNORECASE
)
_SAMPLING_DURATION_RE = re.compile(
    r"Sampling process\b.*?\bfor\s+(\d+(?:\.\d+)?)\s*seconds?", re.IGNORECASE
)


@dataclasses.dataclass
class SampleFrame:
    indent: int
    count: int
    symbol: str
    binary: str
    self_count: int = 0


@dataclasses.dataclass
class ParsedSample:
    ok: bool
    error: str | None = None
    process_name: str | None = None
    pid: int | None = None
    duration_sec: float | None = None
    header_total_samples: int | None = None
    call_graph_total_samples: int = 0
    total_samples: int = 0
    frame_count: int = 0
    symbol_count: int = 0
    # symbol -> {"binary", "inclusive_samples", "self_samples", "frames"}
    symbols: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)


def _clean_symbol(rest: str) -> tuple[str, str]:
    match = _FRAME_TAIL_RE.match(rest)
    if match:
        return match.group("symbol").strip(), match.group("binary").strip()
    cleaned = _ADDR_RE.sub("", rest).strip()
    # Fall back to the first token if the frame has an unrecognized tail.
    token = cleaned.split()[0] if cleaned else "unknown"
    return token, "unknown"


def parse_sample_dump(text: str) -> ParsedSample:
    """Parse one macOS ``sample`` text dump into aggregated symbol samples."""
    if not isinstance(text, str) or not text.strip():
        return ParsedSample(ok=False, error="sample dump is empty")

    process_name: str | None = None
    pid: int | None = None
    duration_sec: float | None = None
    header_total: int | None = None

    m_proc = re.search(r"^Process:\s+(.+?)\s+\[(\d+)\]", text, re.MULTILINE)
    if m_proc:
        process_name = m_proc.group(1).strip()
        pid = int(m_proc.group(2))
    else:
        m_analysis = re.search(
            r"Analysis of sampling\s+(.+?)\s+\(pid\s+(\d+)\)", text
        )
        if m_analysis:
            process_name = m_analysis.group(1).strip()
            pid = int(m_analysis.group(2))

    m_dur = _SAMPLING_DURATION_RE.search(text) or _DURATION_RE.search(text)
    if m_dur:
        duration_sec = float(m_dur.group(1))

    m_total = re.search(r"^Total number of samples:\s*(\d+)", text, re.MULTILINE)
    if m_total:
        header_total = int(m_total.group(1))

    lines = text.splitlines()
    try:
        start_idx = next(
            i for i, ln in enumerate(lines) if ln.strip().startswith("Call graph:")
        )
    except StopIteration:
        return ParsedSample(
            ok=False,
            error="sample dump has no 'Call graph:' section",
            process_name=process_name,
            pid=pid,
            duration_sec=duration_sec,
            header_total_samples=header_total,
        )

    frames: list[SampleFrame] = []
    stack: list[SampleFrame] = []
    root_total = 0
    last_frame: SampleFrame | None = None
    for raw_line in lines[start_idx + 1 :]:
        stripped = raw_line.strip()
        if not stripped:
            continue
        if stripped.startswith(
            (
                "Total number of samples:",
                "Total number in stack",
                "Sort by top of stack",
                "Binary Images:",
            )
        ):
            break
        match = _FRAME_LINE_RE.match(raw_line)
        if not match:
            # Continuation / wrapped text line belongs to the previous frame.
            if last_frame is not None:
                extra = stripped
                if extra and not extra.startswith(("|", "+", "!", ":")):
                    last_frame.symbol = f"{last_frame.symbol} {extra}".strip()
            continue
        indent = match.start("count")
        count = int(match.group("count"))
        symbol, binary = _clean_symbol(match.group("rest"))
        frame = SampleFrame(
            indent=indent, count=count, symbol=symbol, binary=binary, self_count=count
        )
        while stack and stack[-1].indent >= indent:
            stack.pop()
        if stack:
            stack[-1].self_count -= count
            frame_parent = stack[-1]
            if frame_parent.self_count < 0:
                frame_parent.self_count = 0
        else:
            root_total += count
        stack.append(frame)
        frames.append(frame)
        last_frame = frame

    if not frames:
        return ParsedSample(
            ok=False,
            error="sample dump call graph contains no sampled frames",
            process_name=process_name,
            pid=pid,
            duration_sec=duration_sec,
            header_total_samples=header_total,
        )

    symbols: dict[str, dict[str, Any]] = {}
    for frame in frames:
        # Ignore synthetic thread-root labels for symbol grouping; their counts
        # still feed call_graph_total_samples above.
        if frame.symbol.startswith("Thread_"):
            continue
        entry = symbols.setdefault(
            frame.symbol,
            {
                "binary": frame.binary,
                "inclusive_samples": 0,
                "self_samples": 0,
                "frames": 0,
            },
        )
        entry["inclusive_samples"] += frame.count
        entry["self_samples"] += max(0, frame.self_count)
        entry["frames"] += 1

    self_total = sum(int(e["self_samples"]) for e in symbols.values())
    total = header_total if header_total is not None else max(root_total, self_total)
    if total <= 0:
        total = max(root_total, self_total)
    if total <= 0:
        return ParsedSample(
            ok=False,
            error="sample dump reports zero samples",
            process_name=process_name,
            pid=pid,
            duration_sec=duration_sec,
            header_total_samples=header_total,
        )

    return ParsedSample(
        ok=True,
        process_name=process_name,
        pid=pid,
        duration_sec=duration_sec,
        header_total_samples=header_total,
        call_graph_total_samples=root_total,
        total_samples=total,
        frame_count=len(frames),
        symbol_count=len(symbols),
        symbols=symbols,
    )


def _matches_any(symbol_lower: str, patterns: Sequence[str]) -> bool:
    return any(p.lower() in symbol_lower for p in patterns)


def _group_key_for_symbol(symbol: str) -> str | None:
    low = symbol.lower()
    for key, _title, patterns in HOTPATH_GROUPS:
        if _matches_any(low, patterns):
            return key
    return None


def _pct(part: int, total: int) -> float:
    if total <= 0:
        return 0.0
    return round(100.0 * float(part) / float(total), 3)


def _delta_pct(base: float | None, cand: float | None) -> float | None:
    if base is None or cand is None:
        return None
    return round(cand - base, 3)


def _reduction_pct(base: float | None, cand: float | None) -> float | None:
    if base is None or cand is None or base <= 0.0:
        return None
    return round(100.0 * (base - cand) / base, 3)


def _sample_summary(parsed: ParsedSample, label: str, source_name: str) -> dict[str, Any]:
    return {
        "label": label,
        "source": source_name,
        "process_name": parsed.process_name,
        "pid": parsed.pid,
        "duration_sec": parsed.duration_sec,
        "total_samples": parsed.total_samples,
        "header_total_samples": parsed.header_total_samples,
        "call_graph_total_samples": parsed.call_graph_total_samples,
        "samples_per_sec": (
            round(parsed.total_samples / parsed.duration_sec, 2)
            if parsed.duration_sec and parsed.duration_sec > 0
            else None
        ),
        "frame_count": parsed.frame_count,
        "symbol_count": parsed.symbol_count,
    }


def _side_metrics(parsed: ParsedSample, symbols: Iterable[str]) -> dict[str, Any]:
    inclusive = 0
    self_samples = 0
    matched = 0
    for sym in symbols:
        entry = parsed.symbols.get(sym)
        if entry is None:
            continue
        matched += 1
        inclusive += int(entry["inclusive_samples"])
        self_samples += int(entry["self_samples"])
    total = parsed.total_samples
    return {
        "symbol_count": matched,
        "inclusive_samples": inclusive,
        "self_samples": self_samples,
        "inclusive_pct": _pct(inclusive, total),
        "self_pct": _pct(self_samples, total),
    }


def build_report(
    baseline_parsed: ParsedSample,
    candidate_parsed: ParsedSample,
    *,
    baseline_label: str,
    candidate_label: str,
    baseline_source: str,
    candidate_source: str,
    mode: str,
) -> dict[str, Any]:
    """Construct the JSON-serializable A/B report from two parsed samples."""
    groups_report: list[dict[str, Any]] = []
    assigned_symbols: set[str] = set()
    overall_base_self = 0
    overall_cand_self = 0
    overall_base_incl = 0
    overall_cand_incl = 0
    overall_base_symbols = 0
    overall_cand_symbols = 0

    for key, title, patterns in HOTPATH_GROUPS:
        matched_symbols = sorted(
            sym
            for sym in set(baseline_parsed.symbols) | set(candidate_parsed.symbols)
            if _matches_any(sym.lower(), patterns)
        )
        base = _side_metrics(baseline_parsed, matched_symbols)
        cand = _side_metrics(candidate_parsed, matched_symbols)
        symbol_rows: list[dict[str, Any]] = []
        for sym in matched_symbols:
            b_entry = baseline_parsed.symbols.get(sym) or {}
            c_entry = candidate_parsed.symbols.get(sym) or {}
            b_self = int(b_entry.get("self_samples", 0))
            c_self = int(c_entry.get("self_samples", 0))
            b_incl = int(b_entry.get("inclusive_samples", 0))
            c_incl = int(c_entry.get("inclusive_samples", 0))
            b_self_pct = _pct(b_self, baseline_parsed.total_samples)
            c_self_pct = _pct(c_self, candidate_parsed.total_samples)
            symbol_rows.append(
                {
                    "symbol": sym,
                    "binary": b_entry.get("binary") or c_entry.get("binary") or "unknown",
                    "baseline_self_samples": b_self,
                    "candidate_self_samples": c_self,
                    "baseline_self_pct": b_self_pct,
                    "candidate_self_pct": c_self_pct,
                    "self_pct_delta": _delta_pct(b_self_pct, c_self_pct),
                    "self_pct_reduction": _reduction_pct(b_self_pct, c_self_pct),
                    "baseline_inclusive_samples": b_incl,
                    "candidate_inclusive_samples": c_incl,
                    "baseline_inclusive_pct": _pct(b_incl, baseline_parsed.total_samples),
                    "candidate_inclusive_pct": _pct(c_incl, candidate_parsed.total_samples),
                }
            )
        symbol_rows.sort(
            key=lambda r: (
                -max(r["baseline_self_samples"], r["candidate_self_samples"]),
                r["symbol"],
            )
        )
        groups_report.append(
            {
                "key": key,
                "title": title,
                "baseline": base,
                "candidate": cand,
                "delta": {
                    "self_samples": cand["self_samples"] - base["self_samples"],
                    "inclusive_samples": cand["inclusive_samples"] - base["inclusive_samples"],
                    "self_pct": _delta_pct(base["self_pct"], cand["self_pct"]),
                    "inclusive_pct": _delta_pct(base["inclusive_pct"], cand["inclusive_pct"]),
                    "self_pct_reduction": _reduction_pct(base["self_pct"], cand["self_pct"]),
                    "inclusive_pct_reduction": _reduction_pct(
                        base["inclusive_pct"], cand["inclusive_pct"]
                    ),
                },
                "symbols": symbol_rows,
            }
        )
        for sym in matched_symbols:
            if sym in assigned_symbols:
                continue
            assigned_symbols.add(sym)
            b_entry = baseline_parsed.symbols.get(sym)
            c_entry = candidate_parsed.symbols.get(sym)
            if b_entry is not None:
                overall_base_self += int(b_entry["self_samples"])
                overall_base_incl += int(b_entry["inclusive_samples"])
                overall_base_symbols += 1
            if c_entry is not None:
                overall_cand_self += int(c_entry["self_samples"])
                overall_cand_incl += int(c_entry["inclusive_samples"])
                overall_cand_symbols += 1

    overall_base_pct = _pct(overall_base_self, baseline_parsed.total_samples)
    overall_cand_pct = _pct(overall_cand_self, candidate_parsed.total_samples)
    status = "unchanged"
    if overall_cand_pct < overall_base_pct - 0.0001:
        status = "improved"
    elif overall_cand_pct > overall_base_pct + 0.0001:
        status = "regressed"

    warnings: list[str] = []
    if baseline_parsed.header_total_samples is None or candidate_parsed.header_total_samples is None:
        warnings.append(
            "one or both dumps lack 'Total number of samples'; call-graph sums were used"
        )
    if baseline_parsed.duration_sec and candidate_parsed.duration_sec:
        if abs(baseline_parsed.duration_sec - candidate_parsed.duration_sec) > 0.5:
            warnings.append(
                f"sample durations differ ({baseline_parsed.duration_sec}s vs "
                f"{candidate_parsed.duration_sec}s); percentage shares are normalized but "
                "re-capture with identical durations for the strongest A/B"
            )
    warnings.append(
        "offline fixture mode uses synthetic dumps; it is never a live WindowServer acceptance claim"
        if mode == "offline-fixture"
        else "offline parser report only; live acceptance still requires the owner-approved "
        "7-fault guard, stable WindowServer PID, and unchanged nvrm610.conf inode"
    )

    return {
        "schema": SCHEMA_VERSION,
        "mode": mode,
        "read_only": True,
        "baseline": _sample_summary(baseline_parsed, baseline_label, baseline_source),
        "candidate": _sample_summary(candidate_parsed, candidate_label, candidate_source),
        "hotpath_summary": {
            "baseline_self_samples": overall_base_self,
            "candidate_self_samples": overall_cand_self,
            "self_samples_delta": overall_cand_self - overall_base_self,
            "baseline_self_pct": overall_base_pct,
            "candidate_self_pct": overall_cand_pct,
            "self_pct_delta": _delta_pct(overall_base_pct, overall_cand_pct),
            "self_pct_reduction": _reduction_pct(overall_base_pct, overall_cand_pct),
            "baseline_inclusive_samples": overall_base_incl,
            "candidate_inclusive_samples": overall_cand_incl,
            "baseline_inclusive_pct": _pct(
                overall_base_incl, baseline_parsed.total_samples
            ),
            "candidate_inclusive_pct": _pct(
                overall_cand_incl, candidate_parsed.total_samples
            ),
            "baseline_matched_symbols": overall_base_symbols,
            "candidate_matched_symbols": overall_cand_symbols,
            "matched_symbol_count": len(assigned_symbols),
            "status": status,
        },
        "groups": groups_report,
        "warnings": warnings,
        "capture_notes": [
            "Control: NVMTL_WS_HOTPATH_OPT=0 -> sudo sample WindowServer 10 -file <baseline.txt>",
            "Candidate: NVMTL_WS_HOTPATH_OPT=1 -> sudo sample WindowServer 10 -file <candidate.txt>",
            "Use the identical desktop workload (120 Hz scroll, window drag, Mission Control) and duration.",
            "Verify the 7 fault counters stay 0->0, WindowServer PID is stable, and nvrm610.conf inode is unchanged.",
        ],
    }


def render_markdown(report: dict[str, Any]) -> str:
    base = report["baseline"]
    cand = report["candidate"]
    hs = report["hotpath_summary"]
    lines: list[str] = [
        "# NullArc P12-1 WindowServer 120 Hz Hot-Path `sample` A/B Report",
        "",
        f"- **Schema:** `{report['schema']}`",
        f"- **Mode:** `{report['mode']}` (read-only parser; no commands executed)",
        f"- **Baseline:** {base['label']} — `{base['source']}` "
        f"({base['duration_sec'] if base['duration_sec'] is not None else 'n/a'}s, "
        f"{base['total_samples']} samples, pid {base['pid'] if base['pid'] is not None else 'n/a'})",
        f"- **Candidate:** {cand['label']} — `{cand['source']}` "
        f"({cand['duration_sec'] if cand['duration_sec'] is not None else 'n/a'}s, "
        f"{cand['total_samples']} samples, pid {cand['pid'] if cand['pid'] is not None else 'n/a'})",
        "",
        "## Hot-Path Summary",
        "",
        "| Metric | Baseline | Candidate | Delta | Reduction |",
        "|---|---:|---:|---:|---:|",
    ]

    def _fmt(v: Any, suffix: str = "") -> str:
        if v is None:
            return "n/a"
        if isinstance(v, float):
            return f"{v:.3f}{suffix}"
        return f"{v}{suffix}"

    lines.extend(
        [
            f"| Overall hot-path self samples | {hs['baseline_self_samples']} | "
            f"{hs['candidate_self_samples']} | {hs['self_samples_delta']:+d} | "
            f"{_fmt(hs['self_pct_reduction'], '%')} |",
            f"| Overall hot-path self share | {_fmt(hs['baseline_self_pct'], '%')} | "
            f"{_fmt(hs['candidate_self_pct'], '%')} | {_fmt(hs['self_pct_delta'], ' pp')} | "
            f"{_fmt(hs['self_pct_reduction'], '%')} |",
            f"| Overall hot-path inclusive share | {_fmt(hs['baseline_inclusive_pct'], '%')} | "
            f"{_fmt(hs['candidate_inclusive_pct'], '%')} | — | — |",
            f"| Matched hot-path symbols | {hs['baseline_matched_symbols']} | "
            f"{hs['candidate_matched_symbols']} | — | — |",
            "",
            f"**Status:** `{hs['status']}` (normalized by total samples; "
            "negative self-share delta is an improvement).",
            "",
            "## Symbol Groups",
            "",
            "| Group | Baseline self % | Candidate self % | Delta (pp) | Reduction | "
            "Baseline self | Candidate self |",
            "|---|---:|---:|---:|---:|---:|---:|",
        ]
    )
    for grp in report["groups"]:
        b = grp["baseline"]
        c = grp["candidate"]
        d = grp["delta"]
        lines.append(
            f"| {grp['title']} (`{grp['key']}`) | {_fmt(b['self_pct'], '%')} | "
            f"{_fmt(c['self_pct'], '%')} | {_fmt(d['self_pct'], ' pp')} | "
            f"{_fmt(d['self_pct_reduction'], '%')} | {b['self_samples']} | {c['self_samples']} |"
        )

    lines.extend(
        [
            "",
            "## Top Hot-Path Symbols",
            "",
            "| Symbol | Binary | Base self | Cand self | Base self % | Cand self % | Delta (pp) | Reduction |",
            "|---|---|---:|---:|---:|---:|---:|---:|",
        ]
    )
    all_symbol_rows: list[dict[str, Any]] = []
    for grp in report["groups"]:
        all_symbol_rows.extend(grp["symbols"])
    all_symbol_rows.sort(
        key=lambda r: (
            -max(r["baseline_self_samples"], r["candidate_self_samples"]),
            r["symbol"],
        )
    )
    for row in all_symbol_rows[:24]:
        lines.append(
            f"| `{row['symbol']}` | `{row['binary']}` | {row['baseline_self_samples']} | "
            f"{row['candidate_self_samples']} | {_fmt(row['baseline_self_pct'], '%')} | "
            f"{_fmt(row['candidate_self_pct'], '%')} | {_fmt(row['self_pct_delta'], ' pp')} | "
            f"{_fmt(row['self_pct_reduction'], '%')} |"
        )
    if not all_symbol_rows:
        lines.append("| _no hot-path symbols matched_ | — | 0 | 0 | 0.000% | 0.000% | n/a | n/a |")

    lines.extend(["", "## Warnings & Capture Notes", ""])
    for warning in report.get("warnings", []):
        lines.append(f"- {warning}")
    for note in report.get("capture_notes", []):
        lines.append(f"- {note}")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Built-in offline fixture (deterministic synthetic sample dumps)
# ---------------------------------------------------------------------------
def _fixture_dump(candidate: bool) -> str:
    """Build a realistic macOS `sample` text dump for offline parser tests.

    Baseline models a hot-path-heavy WindowServer sample; candidate shifts the
    hot-path frames down and moves samples to non-hotpath compositor frames.
    """
    total = 10000
    # (thread samples, [(frame path, count), ...]) where frame paths nest.
    if not candidate:
        stacks: list[tuple[int, list[tuple[str, str, int]]]] = [
            (
                6500,
                [
                    ("start", "dyld", 6500),
                    ("main", "WindowServer", 6500),
                    ("SLSCompositeFrame", "SkyLight", 6500),
                    (
                        "-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]",
                        "NVMTLDriver",
                        2600,
                    ),
                    ("nvmtl_surface_keep", "NVMTLDriver", 1300),
                    (
                        "-[NVMTLRenderCommandEncoder setRenderPipelineState:]",
                        "NVMTLDriver",
                        900,
                    ),
                    ("nvmtl_ws_enc_set_viewport", "NVMTLDriver", 700),
                    ("nvmtl_ws_sampler_cache_lookup", "NVMTLDriver", 600),
                    ("MetalFlush", "Metal", 400),
                ],
            ),
            (
                3500,
                [
                    ("start", "dyld", 3500),
                    ("main", "WindowServer", 3500),
                    ("SLSCompositorIdle", "SkyLight", 3500),
                ],
            ),
        ]
    else:
        stacks = [
            (
                6500,
                [
                    ("start", "dyld", 6500),
                    ("main", "WindowServer", 6500),
                    ("SLSCompositeFrame", "SkyLight", 6500),
                    ("CASurfacePresent", "QuartzCore", 2750),
                    (
                        "-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]",
                        "NVMTLDriver",
                        1000,
                    ),
                    ("nvmtl_surface_keep", "NVMTLDriver", 500),
                    (
                        "-[NVMTLRenderCommandEncoder setRenderPipelineState:]",
                        "NVMTLDriver",
                        450,
                    ),
                    ("nvmtl_ws_enc_set_viewport", "NVMTLDriver", 350),
                    ("nvmtl_ws_sampler_cache_lookup", "NVMTLDriver", 250),
                    ("MetalFlush", "Metal", 200),
                ],
            ),
            (
                3500,
                [
                    ("start", "dyld", 3500),
                    ("main", "WindowServer", 3500),
                    ("SLSCompositorIdle", "SkyLight", 3500),
                ],
            ),
        ]

    out: list[str] = [
        "Analysis of sampling WindowServer (pid 204) every 1 millisecond",
        "Process:         WindowServer [204]",
        "Path:            /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer",
        "Sample duration: 10.000000 seconds",
        "Call graph:",
    ]
    for thread_idx, (thread_total, path) in enumerate(stacks):
        out.append(
            f"    {thread_total} Thread_{1000 + thread_idx}   "
            f"DispatchQueue_{thread_idx + 1}: com.apple.main-thread  (serial)"
        )
        depth = 1
        for idx, (symbol, binary, count) in enumerate(path):
            # sample's tree prefix grows by 2 spaces per nesting level.
            if count == 0:
                continue
            prefix = "    " + "+ " + ("  " * depth)
            # Use the parent count for intermediate frames when child counts differ.
            out.append(
                f"{prefix}{count} {symbol}  (in {binary}) + {idx * 16}  "
                f"[0x{0x100000 + idx * 0x40 + thread_idx:x}]"
            )
            depth += 1
    out.extend(
        [
            f"Total number of samples: {total}",
            "Sort by top of stack, same collapsed (when sample count is >= 10):",
            "        1000 Thread_1000",
            "Binary Images:",
            "        0x100000 - 0x120000 +WindowServer (0.1) <00000000-0000-0000-0000-000000000001>",
        ]
    )
    return "\n".join(out) + "\n"


def offline_fixture_dumps() -> tuple[str, str]:
    """Return `(baseline_dump_text, candidate_dump_text)` with zero host reads."""
    return _fixture_dump(False), _fixture_dump(True)


def run_offline_fixture() -> dict[str, Any]:
    baseline_text, candidate_text = offline_fixture_dumps()
    base = parse_sample_dump(baseline_text)
    cand = parse_sample_dump(candidate_text)
    if not base.ok or not cand.ok:
        raise RuntimeError(
            f"offline fixture failed to parse: baseline={base.error} candidate={cand.error}"
        )
    return build_report(
        base,
        cand,
        baseline_label="NVMTL_WS_HOTPATH_OPT=0 (offline fixture)",
        candidate_label="NVMTL_WS_HOTPATH_OPT=1 (offline fixture)",
        baseline_source="<offline-fixture:baseline>",
        candidate_source="<offline-fixture:candidate>",
        mode="offline-fixture",
    )


def _read_dump(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Read-only P12-1 WindowServer 120 Hz sample A/B report generator "
            "(parses existing sample dumps; never runs sample/sysctl)."
        )
    )
    parser.add_argument("--baseline", default=None, help="Baseline sample dump (NVMTL_WS_HOTPATH_OPT=0)")
    parser.add_argument("--candidate", default=None, help="Candidate sample dump (NVMTL_WS_HOTPATH_OPT=1)")
    parser.add_argument(
        "--label-baseline",
        default="NVMTL_WS_HOTPATH_OPT=0 (baseline)",
        help="Human-readable baseline label",
    )
    parser.add_argument(
        "--label-candidate",
        default="NVMTL_WS_HOTPATH_OPT=1 (hot-path enabled)",
        help="Human-readable candidate label",
    )
    parser.add_argument(
        "--offline-fixture",
        action="store_true",
        help="Parse deterministic built-in synthetic dumps instead of reading files (100%% offline)",
    )
    parser.add_argument(
        "--format",
        choices=("markdown", "json"),
        default="markdown",
        help="Stdout format (default: markdown)",
    )
    parser.add_argument("--json-out", default=None, help="Optional JSON report output path")
    parser.add_argument("--md-out", default=None, help="Optional Markdown report output path")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    if args.offline_fixture:
        if args.baseline or args.candidate:
            sys.stderr.write(
                "p12_ws_hotpath_ab: --offline-fixture cannot be combined with --baseline/--candidate\n"
            )
            return 2
        report = run_offline_fixture()
    else:
        if not args.baseline or not args.candidate:
            sys.stderr.write(
                "p12_ws_hotpath_ab: --baseline and --candidate are required "
                "(or pass --offline-fixture)\n"
            )
            return 2
        base_path = pathlib.Path(args.baseline)
        cand_path = pathlib.Path(args.candidate)
        try:
            base_text = _read_dump(base_path)
            cand_text = _read_dump(cand_path)
        except OSError as exc:
            sys.stderr.write(f"p12_ws_hotpath_ab: cannot read sample dump: {exc}\n")
            return 1
        base = parse_sample_dump(base_text)
        cand = parse_sample_dump(cand_text)
        errors: list[str] = []
        if not base.ok:
            errors.append(f"baseline ({base_path.name}): {base.error}")
        if not cand.ok:
            errors.append(f"candidate ({cand_path.name}): {cand.error}")
        if errors:
            sys.stderr.write("p12_ws_hotpath_ab: parse failed: " + "; ".join(errors) + "\n")
            return 1
        report = build_report(
            base,
            cand,
            baseline_label=args.label_baseline,
            candidate_label=args.label_candidate,
            baseline_source=base_path.name,
            candidate_source=cand_path.name,
            mode="files",
        )

    json_text = json.dumps(report, indent=2, sort_keys=True) + "\n"
    md_text = render_markdown(report)
    if args.json_out:
        out = pathlib.Path(args.json_out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json_text, encoding="utf-8")
    if args.md_out:
        out = pathlib.Path(args.md_out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(md_text, encoding="utf-8")
    sys.stdout.write(json_text if args.format == "json" else md_text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
