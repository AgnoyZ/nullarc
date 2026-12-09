#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate and summarize a paired-run Phx event-wait benchmark manifest.

This is an **offline** tool. Importing or running it never executes a workload,
opens an I/O Kit service, reads a sysctl, samples power, changes SMU or clock
policy, loads a kext, sleeps, or reboots. It consumes a JSON manifest that an
owner-present live run produced and emits a deterministic JSON report.

The manifest must describe interleaved control/candidate pairs. Every run
records workload identity, correctness, CPU time, submit-to-completion samples,
idle-power provenance and units, thermal/clock state, and the exact sample
order. The full input manifest is copied into the result as raw evidence.

Statistics are nearest-rank, matching ``tools/build34_present_profile.py``:
P50 is ``ordered[(n - 1) // 2]`` and P95 is
``ordered[ceil(0.95 * n) - 1]``.
"""

from __future__ import annotations

import argparse
import copy
import json
import math
import sys
from pathlib import Path

SCHEMA = "phx-event-wait-paired/v1"
RESULT_SCHEMA = "phx-event-wait-paired-result/v1"

ROLES = ("control", "candidate")
SCHEMES = ("alternating", "counterbalanced")
POWER_SOURCES = ("powermetrics", "wall-meter", "smu-telemetry", "none")
POWER_UNITS = ("mW", "uW", "W")

STAT_LATENCY = "ns"
STAT_CPU = "ns"
STAT_TEMP = "celsius"
STAT_CLOCK = "MHz"


def _fail(message: str) -> None:
    raise ValueError(message)


def _obj(value, name: str) -> dict:
    if not isinstance(value, dict):
        _fail(f"{name} must be an object")
    return value


def _keys(obj: dict, name: str, required, optional=()) -> None:
    missing = [key for key in required if key not in obj]
    if missing:
        _fail(f"{name} is missing: {', '.join(missing)}")
    extra = sorted(set(obj) - set(required) - set(optional))
    if extra:
        _fail(f"{name} has unknown keys: {', '.join(extra)}")


def _str(value, name: str) -> str:
    if not isinstance(value, str) or not value.strip():
        _fail(f"{name} must be a non-empty string")
    return value


def _int(value, name: str, minimum: int | None = None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        _fail(f"{name} must be an integer")
    if minimum is not None and value < minimum:
        _fail(f"{name} must be >= {minimum}")
    return value


def _num(value, name: str, minimum: float | None = 0) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        _fail(f"{name} must be a number")
    if not math.isfinite(value):
        _fail(f"{name} must be finite")
    if minimum is not None and value < minimum:
        _fail(f"{name} must be >= {minimum}")
    return value


def _hex(value, name: str, length: int) -> str:
    _str(value, name)
    if len(value) != length or any(ch not in "0123456789abcdefABCDEF" for ch in value):
        _fail(f"{name} must be {length} hexadecimal characters")
    return value.lower()


def _summary(values, unit: str) -> dict:
    ordered = sorted(values)
    count = len(ordered)
    return {
        "count": count,
        "unit": unit,
        "min": ordered[0],
        "p50": ordered[(count - 1) // 2],
        "p95": ordered[math.ceil(0.95 * count) - 1],
        "max": ordered[-1],
        "mean": sum(ordered) / count,
    }


def _spread(values, unit: str) -> dict:
    return {
        "count": len(values),
        "unit": unit,
        "min": min(values),
        "mean": sum(values) / len(values),
        "max": max(values),
    }


def _p50(values) -> int:
    ordered = sorted(values)
    return ordered[(len(ordered) - 1) // 2]


def validate(manifest) -> None:
    """Raise ValueError unless *manifest* is a complete paired-run record."""
    root = _obj(manifest, "manifest")
    _keys(root, "manifest", ("schema", "workload", "measurement", "pairing", "samples"))
    if root["schema"] != SCHEMA:
        _fail(f"manifest.schema must be {SCHEMA!r}")

    workload = _obj(root["workload"], "workload")
    _keys(workload, "workload",
          ("id", "binary_sha256", "source_commit", "driver", "parameters"),
          ("description",))
    _str(workload["id"], "workload.id")
    _hex(workload["binary_sha256"], "workload.binary_sha256", 64)
    _hex(workload["source_commit"], "workload.source_commit", 40)
    if "description" in workload:
        _str(workload["description"], "workload.description")

    driver = _obj(workload["driver"], "workload.driver")
    _keys(driver, "workload.driver",
          ("PhxBringup_build", "PhxBringup_sha256", "PhxAccel_sha256", "sysctl"))
    _int(driver["PhxBringup_build"], "workload.driver.PhxBringup_build", 1)
    _hex(driver["PhxBringup_sha256"], "workload.driver.PhxBringup_sha256", 64)
    _hex(driver["PhxAccel_sha256"], "workload.driver.PhxAccel_sha256", 64)
    sysctl = _obj(driver["sysctl"], "workload.driver.sysctl")
    if not sysctl:
        _fail("workload.driver.sysctl must name at least one recorded control")
    for key, value in sysctl.items():
        _str(key, "workload.driver.sysctl key")
        _int(value, f"workload.driver.sysctl[{key!r}]")

    parameters = _obj(workload["parameters"], "workload.parameters")
    if not parameters:
        _fail("workload.parameters must not be empty")
    _int(parameters.get("iterations"), "workload.parameters.iterations", 1)
    _int(parameters.get("warmup"), "workload.parameters.warmup", 0)
    for key, value in parameters.items():
        _str(key, "workload.parameters key")
        if not isinstance(value, (bool, int, float, str)):
            _fail(f"workload.parameters[{key!r}] must be a JSON scalar")

    measurement = _obj(root["measurement"], "measurement")
    _keys(measurement, "measurement",
          ("latency_unit", "cpu_time_unit", "idle_power", "thermal_clock"))
    if measurement["latency_unit"] != STAT_LATENCY:
        _fail(f"measurement.latency_unit must be {STAT_LATENCY!r}")
    if measurement["cpu_time_unit"] != STAT_CPU:
        _fail(f"measurement.cpu_time_unit must be {STAT_CPU!r}")
    power = _obj(measurement["idle_power"], "measurement.idle_power")
    _keys(power, "measurement.idle_power", ("measured", "source", "unit"))
    if not isinstance(power["measured"], bool):
        _fail("measurement.idle_power.measured must be a boolean")
    if power["source"] not in POWER_SOURCES:
        _fail(f"measurement.idle_power.source must be one of {POWER_SOURCES}")
    if power["unit"] not in POWER_UNITS:
        _fail(f"measurement.idle_power.unit must be one of {POWER_UNITS}")
    if power["measured"] and power["source"] == "none":
        _fail("measured idle power needs a real source, not 'none'")
    thermal = _obj(measurement["thermal_clock"], "measurement.thermal_clock")
    _keys(thermal, "measurement.thermal_clock", ("source", "temperature_unit", "clock_unit"))
    _str(thermal["source"], "measurement.thermal_clock.source")
    if thermal["temperature_unit"] != STAT_TEMP:
        _fail(f"measurement.thermal_clock.temperature_unit must be {STAT_TEMP!r}")
    if thermal["clock_unit"] != STAT_CLOCK:
        _fail(f"measurement.thermal_clock.clock_unit must be {STAT_CLOCK!r}")

    pairing = _obj(root["pairing"], "pairing")
    _keys(pairing, "pairing", ("scheme", "seed", "control", "candidate"))
    scheme = pairing["scheme"]
    if scheme not in SCHEMES:
        _fail(f"pairing.scheme must be one of {SCHEMES}")
    _int(pairing["seed"], "pairing.seed", 0)
    control = _str(pairing["control"], "pairing.control")
    candidate = _str(pairing["candidate"], "pairing.candidate")
    if control == candidate:
        _fail("pairing.control and pairing.candidate must differ")

    samples = root["samples"]
    if not isinstance(samples, list):
        _fail("samples must be a list")
    if len(samples) < 2 or len(samples) % 2:
        _fail("samples must contain an even number of runs (at least one pair)")

    orders = set()
    pairs: dict[int, list] = {}
    power_values = []
    for index, sample in enumerate(samples):
        name = f"samples[{index}]"
        sample = _obj(sample, name)
        _keys(sample, name,
              ("order", "pair", "role", "cpu_time_ns", "latency_ns",
               "correctness", "thermal_clock"),
              ("idle_power", "note"))
        order = _int(sample["order"], f"{name}.order", 0)
        if order in orders:
            _fail(f"{name}.order {order} is duplicated")
        orders.add(order)
        pair = _int(sample["pair"], f"{name}.pair", 0)
        role = sample["role"]
        if role not in ROLES:
            _fail(f"{name}.role must be one of {ROLES}")
        _int(sample["cpu_time_ns"], f"{name}.cpu_time_ns", 0)

        latency = sample["latency_ns"]
        if not isinstance(latency, list) or not latency:
            _fail(f"{name}.latency_ns must be a non-empty list")
        for value in latency:
            _int(value, f"{name}.latency_ns entry", 1)

        correctness = _obj(sample["correctness"], f"{name}.correctness")
        _keys(correctness, f"{name}.correctness", ("verified", "mismatches", "checks"))
        if correctness["verified"] is not True:
            _fail(f"{name}.correctness.verified must be true")
        if _int(correctness["mismatches"], f"{name}.correctness.mismatches", 0) != 0:
            _fail(f"{name}.correctness.mismatches must be zero")
        checks = _obj(correctness["checks"], f"{name}.correctness.checks")
        if not checks:
            _fail(f"{name}.correctness.checks must not be empty")
        for check_name, result in checks.items():
            _str(check_name, f"{name}.correctness.checks key")
            if isinstance(result, bool):
                if not result:
                    _fail(f"{name}.correctness.checks[{check_name!r}] failed")
            elif not isinstance(result, int) or result != 0:
                _fail(f"{name}.correctness.checks[{check_name!r}] must be true or zero")

        thermal_sample = _obj(sample["thermal_clock"], f"{name}.thermal_clock")
        _keys(thermal_sample, f"{name}.thermal_clock",
              ("package_temp_c", "gfx_clock_mhz", "soc_clock_mhz"))
        _num(thermal_sample["package_temp_c"], f"{name}.thermal_clock.package_temp_c", 0)
        _num(thermal_sample["gfx_clock_mhz"], f"{name}.thermal_clock.gfx_clock_mhz", 0)
        _num(thermal_sample["soc_clock_mhz"], f"{name}.thermal_clock.soc_clock_mhz", 0)

        if "idle_power" in sample:
            power_values.append(_num(sample["idle_power"], f"{name}.idle_power", 0))
        if "note" in sample:
            _str(sample["note"], f"{name}.note")
        pairs.setdefault(pair, []).append((order, role))

    pair_count = len(samples) // 2
    if sorted(pairs) != list(range(pair_count)):
        _fail(f"pair ids must be exactly 0..{pair_count - 1}")
    if sorted(orders) != list(range(len(samples))):
        _fail(f"order values must be exactly 0..{len(samples) - 1}")

    first_roles = []
    for pair in range(pair_count):
        entries = pairs[pair]
        if len(entries) != 2:
            _fail(f"pair {pair} must have exactly two runs")
        if sorted(role for _, role in entries) != ["candidate", "control"]:
            _fail(f"pair {pair} must contain one control and one candidate")
        if sorted(order for order, _ in entries) != [2 * pair, 2 * pair + 1]:
            _fail(f"pair {pair} must occupy adjacent orders {2 * pair} and {2 * pair + 1}")
        first_roles.append(min(entries)[1])

    if len(first_roles) > 1:
        if scheme == "alternating":
            if any(a == b for a, b in zip(first_roles, first_roles[1:])):
                _fail("alternating scheme requires the within-pair order to flip every pair")
        else:
            allowed = 0 if len(first_roles) % 2 == 0 else 1
            if abs(first_roles.count("control") - first_roles.count("candidate")) > allowed:
                _fail("counterbalanced scheme requires an even split of first roles")

    if power["measured"] and not power_values:
        _fail("measured idle power declared but no sample carries idle_power")
    if not power["measured"] and power_values:
        _fail("sample idle_power values require measurement.idle_power.measured = true")


def summarize(manifest) -> dict:
    """Validate *manifest* and return a deterministic paired-run report."""
    validate(manifest)

    workload = manifest["workload"]
    measurement = manifest["measurement"]
    pairing = manifest["pairing"]
    samples = manifest["samples"]
    pair_count = len(samples) // 2

    by_role = {role: [] for role in ROLES}
    for sample in samples:
        by_role[sample["role"]].append(sample)

    latency = {
        role: _summary([value for sample in by_role[role] for value in sample["latency_ns"]],
                       STAT_LATENCY)
        for role in ROLES
    }
    cpu = {
        role: _summary([sample["cpu_time_ns"] for sample in by_role[role]], STAT_CPU)
        for role in ROLES
    }

    pairs: dict[int, dict[str, dict]] = {pair: {} for pair in range(pair_count)}
    for sample in samples:
        pairs[sample["pair"]][sample["role"]] = sample

    latency_deltas, cpu_deltas = [], []
    for pair in range(pair_count):
        control = pairs[pair]["control"]
        candidate = pairs[pair]["candidate"]
        latency_deltas.append(_p50(candidate["latency_ns"]) - _p50(control["latency_ns"]))
        cpu_deltas.append(candidate["cpu_time_ns"] - control["cpu_time_ns"])

    def role_thermal(role, key):
        return _spread([sample["thermal_clock"][key] for sample in by_role[role]],
                       STAT_TEMP if key == "package_temp_c" else STAT_CLOCK)

    power_values = [sample["idle_power"] for sample in samples if "idle_power" in sample]
    idle_power = {
        "measured": measurement["idle_power"]["measured"],
        "source": measurement["idle_power"]["source"],
        "unit": measurement["idle_power"]["unit"],
        "values": power_values,
        "summary": _summary(power_values, measurement["idle_power"]["unit"])
        if power_values else None,
    }

    total_checks = sum(len(sample["correctness"]["checks"]) for sample in samples)

    return {
        "schema": RESULT_SCHEMA,
        "workload": copy.deepcopy(workload),
        "methodology": {
            "scheme": pairing["scheme"],
            "seed": pairing["seed"],
            "variants": {"control": pairing["control"], "candidate": pairing["candidate"]},
            "pairs": pair_count,
            "runs": len(samples),
            "order_balanced": True,
            "statistic": "nearest-rank: P50=ordered[(n-1)//2], P95=ordered[ceil(0.95*n)-1]",
            "paired_delta": "candidate minus control; latency uses each run's P50, CPU uses run total",
            "offline_harness": True,
            "executed_workload": False,
            "measured_power": measurement["idle_power"]["measured"],
        },
        "correctness": {
            "all_verified": True,
            "total_mismatches": 0,
            "checks_executed": total_checks,
            "runs": [
                {
                    "order": sample["order"],
                    "pair": sample["pair"],
                    "role": sample["role"],
                    "verified": sample["correctness"]["verified"],
                    "mismatches": sample["correctness"]["mismatches"],
                    "checks": copy.deepcopy(sample["correctness"]["checks"]),
                }
                for sample in sorted(samples, key=lambda item: item["order"])
            ],
        },
        "cpu_time": {
            "unit": STAT_CPU,
            "control": cpu["control"],
            "candidate": cpu["candidate"],
            "paired_delta": _summary(cpu_deltas, STAT_CPU),
        },
        "submit_to_completion": {
            "unit": STAT_LATENCY,
            "control": latency["control"],
            "candidate": latency["candidate"],
            "paired_delta_p50": _summary(latency_deltas, STAT_LATENCY),
        },
        "idle_power": idle_power,
        "thermal_clock": {
            "source": measurement["thermal_clock"]["source"],
            "temperature_unit": STAT_TEMP,
            "clock_unit": STAT_CLOCK,
            "control": {
                "package_temp_c": role_thermal("control", "package_temp_c"),
                "gfx_clock_mhz": role_thermal("control", "gfx_clock_mhz"),
                "soc_clock_mhz": role_thermal("control", "soc_clock_mhz"),
            },
            "candidate": {
                "package_temp_c": role_thermal("candidate", "package_temp_c"),
                "gfx_clock_mhz": role_thermal("candidate", "gfx_clock_mhz"),
                "soc_clock_mhz": role_thermal("candidate", "soc_clock_mhz"),
            },
        },
        "sample_order": [
            {
                "order": sample["order"],
                "pair": sample["pair"],
                "role": sample["role"],
                "latency_samples": len(sample["latency_ns"]),
                "latency_p50_ns": _p50(sample["latency_ns"]),
                "cpu_time_ns": sample["cpu_time_ns"],
                "package_temp_c": sample["thermal_clock"]["package_temp_c"],
                "gfx_clock_mhz": sample["thermal_clock"]["gfx_clock_mhz"],
                "soc_clock_mhz": sample["thermal_clock"]["soc_clock_mhz"],
                "idle_power": sample.get("idle_power"),
            }
            for sample in sorted(samples, key=lambda item: item["order"])
        ],
        "raw_manifest": copy.deepcopy(manifest),
    }


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True,
                        help="paired-run JSON manifest produced by an owner-present live run")
    parser.add_argument("--out", type=Path,
                        help="write the result JSON here instead of stdout")
    args = parser.parse_args(argv)
    try:
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        result = summarize(manifest)
    except (OSError, json.JSONDecodeError, ValueError) as error:
        print(f"event-wait benchmark: {error}", file=sys.stderr)
        return 2
    text = json.dumps(result, indent=2) + "\n"
    if args.out:
        args.out.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())