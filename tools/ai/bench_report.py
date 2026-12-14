#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Normalize `llama-bench -o json` output into a GPU-vs-CPU JSON/markdown report.

The wrapper (tools/ai/nullarc-ai.sh) runs llama-bench twice: once with
`-ngl 99` (Vulkan GPU) and once with `-ngl 0` (CPU baseline).  llama-bench emits
one entry per test; prompt processing (pp) is the entry with n_prompt > 0 and
n_gen == 0, token generation (tg) is the entry with n_prompt == 0 and n_gen > 0.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any


class BenchReportError(Exception):
    pass


def load_bench(path: Path) -> list[dict[str, Any]]:
    try:
        text = path.read_text()
    except OSError as exc:
        raise BenchReportError(f"cannot read {path}: {exc}") from exc
    try:
        data = json.loads(text)
    except json.JSONDecodeError as exc:
        raise BenchReportError(f"invalid JSON in {path}: {exc}") from exc
    if not isinstance(data, list) or not data:
        raise BenchReportError(f"{path}: expected a non-empty JSON array")
    for entry in data:
        if not isinstance(entry, dict):
            raise BenchReportError(f"{path}: expected JSON objects in the array")
    return data


def _pick(entries: list[dict[str, Any]], *, prompt: bool) -> dict[str, Any] | None:
    for entry in entries:
        n_prompt = int(entry.get("n_prompt") or 0)
        n_gen = int(entry.get("n_gen") or 0)
        if prompt and n_prompt > 0 and n_gen == 0:
            return entry
        if not prompt and n_prompt == 0 and n_gen > 0:
            return entry
    return None


def _rate(entry: dict[str, Any] | None) -> float | None:
    if not entry:
        return None
    try:
        return float(entry["avg_ts"])
    except (KeyError, TypeError, ValueError):
        return None


def _stddev(entry: dict[str, Any] | None) -> float | None:
    if not entry:
        return None
    try:
        return float(entry["stddev_ts"])
    except (KeyError, TypeError, ValueError):
        return None


def _mode(entries: list[dict[str, Any]], label: str) -> dict[str, Any]:
    pp = _pick(entries, prompt=True)
    tg = _pick(entries, prompt=False)
    first = pp or tg or entries[0]
    return {
        "label": label,
        "n_gpu_layers": first.get("n_gpu_layers"),
        "backends": first.get("backends"),
        "gpu_info": first.get("gpu_info"),
        "model_type": first.get("model_type"),
        "model_size_bytes": first.get("model_size"),
        "n_prompt": int((pp or {}).get("n_prompt") or 0),
        "n_gen": int((tg or {}).get("n_gen") or 0),
        "pp_ts": _rate(pp),
        "pp_stddev_ts": _stddev(pp),
        "tg_ts": _rate(tg),
        "tg_stddev_ts": _stddev(tg),
        "build_commit": first.get("build_commit"),
    }


def _ratio(numerator: float | None, denominator: float | None) -> float | None:
    if numerator is None or denominator in (None, 0):
        return None
    return numerator / denominator


def build_report(gpu_entries: list[dict[str, Any]],
                 cpu_entries: list[dict[str, Any]] | None = None,
                 model: str | None = None) -> dict[str, Any]:
    gpu = _mode(gpu_entries, "gpu")
    cpu = _mode(cpu_entries, "cpu") if cpu_entries else None
    report: dict[str, Any] = {
        "model": model or gpu.get("model_type"),
        "gpu": gpu,
        "cpu": cpu,
        "speedup": {
            "pp": _ratio(gpu["pp_ts"], cpu["pp_ts"] if cpu else None),
            "tg": _ratio(gpu["tg_ts"], cpu["tg_ts"] if cpu else None),
        },
    }
    report["verdict"] = {
        "gpu_pp_at_least_cpu": (
            None if cpu is None or gpu["pp_ts"] is None or cpu["pp_ts"] is None
            else gpu["pp_ts"] >= cpu["pp_ts"]
        ),
        "gpu_tg_at_least_cpu": (
            None if cpu is None or gpu["tg_ts"] is None or cpu["tg_ts"] is None
            else gpu["tg_ts"] >= cpu["tg_ts"]
        ),
    }
    return report


def _fmt(value: float | None, digits: int = 2) -> str:
    return "n/a" if value is None else f"{value:.{digits}f}"


def _fmt_x(value: float | None) -> str:
    return "n/a" if value is None else f"{value:.2f}x"


def render_markdown(report: dict[str, Any]) -> str:
    name = report.get("model") or "model"
    lines = [
        f"# Local 780M inference benchmark: {name}",
        "",
        "| Mode | GPU layers | Backend | pp t/s | tg t/s |",
        "| --- | ---: | --- | ---: | ---: |",
    ]
    for key in ("gpu", "cpu"):
        mode = report.get(key)
        if not mode:
            continue
        lines.append(
            f"| {mode['label']} | {mode.get('n_gpu_layers')} | "
            f"{mode.get('backends')} | {_fmt(mode.get('pp_ts'))} | "
            f"{_fmt(mode.get('tg_ts'))} |"
        )
    speedup = report.get("speedup", {})
    lines += [
        "",
        f"GPU/CPU speedup: prompt {_fmt_x(speedup.get('pp'))}, "
        f"generation {_fmt_x(speedup.get('tg'))}.",
        "",
    ]
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gpu", required=True, type=Path, help="llama-bench JSON from the Vulkan run")
    parser.add_argument("--cpu", type=Path, help="llama-bench JSON from the -ngl 0 baseline")
    parser.add_argument("--model", help="model identifier for the report")
    parser.add_argument("--out", type=Path, help="write the normalized JSON report here")
    parser.add_argument("--markdown", type=Path, help="write a markdown report here")
    args = parser.parse_args(argv)

    try:
        gpu = load_bench(args.gpu)
        cpu = load_bench(args.cpu) if args.cpu else None
        report = build_report(gpu, cpu, args.model)
    except BenchReportError as exc:
        print(f"bench_report: {exc}", file=sys.stderr)
        return 2

    text = json.dumps(report, indent=2, sort_keys=True)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text + "\n")
        print(f"bench_report: wrote {args.out}", file=sys.stderr)
    else:
        print(text)

    markdown = render_markdown(report)
    if args.markdown:
        args.markdown.parent.mkdir(parents=True, exist_ok=True)
        args.markdown.write_text(markdown)
        print(markdown)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())