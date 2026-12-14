# Event-wait benchmark: paired-run methodology (Item #39)

**Status: offline tooling only.** This document and
`tools/build34_event_wait_benchmark.py` define and validate a reproducible
paired-run record for the Phx completion-hint event wait. Item #39 performed no
live GPU workload, no power measurement, and no SMU/clock-policy change. Any
live collection still requires the owner present and the authorizations listed
at the end of this document.

## Existing event-wait and telemetry surface

The wait path is already staged and validated offline:

- `IOAccelPhxNativeClient::waitExactReceipt` consumes a completion-hint stamp
  from `PhxBringup::exactEventStamp`, parks in `PhxBringup::parkExactEvent`,
  and is woken by `PhxBringup::notifyExactEvent`. Invalidation goes through
  `PhxBringup::invalidateExactQueues`.
- The staged path, its ASan/UBSan/TSan checks (481 each), and the five rejected
  broken variants are recorded in
  `docs/validation/build34-r3-event-wait-offline-20261121.json`; the CPU fixture
  is `tests/test_build34_exact_event_wait.cpp`.
- Observability that a live run may record alongside this benchmark:
  `src/phxbringup/PhxTelemetry.h` (per-PID `accumulatedGpuNs`, `submitCount`,
  `lastSubmittedAbs`, busy/utilization), and the runtime controls
  `debug.phx_gpu_ts`, `debug.phx_uma_vram`, `debug.phx_uma_vram_*`,
  `debug.phxfb_zc_*`, `debug.phx_hang_kills`.

The harness does not read any of those controls. The manifest records their
values so a result stays attributable to one exact stack. No driver source or
behavior is changed by this item.

## Paired-run protocol

A run compares two variants of the same workload on the same machine and the
same loaded driver stack:

- **control** — the live-verified baseline image (`pairing.control`).
- **candidate** — the completion-hint variant (`pairing.candidate`).
- Everything except the wait mechanism must be identical: binary workload
  identity, parameters, warmup, driver build/SHA-256, and sysctl state.

Measured runs are grouped into pairs. Each pair contains exactly one control
run and one candidate run, and the two occupy adjacent sample-order slots.
To cancel monotonic thermal/clock drift:

- `alternating` (default) — which variant runs first flips on every pair
  (`control,candidate` then `candidate,control`, ...). The validator rejects a
  repeated first role.
- `counterbalanced` — first roles are balanced in blocks; the validator requires
  an even split (a difference of one is allowed only for an odd number of
  pairs).

A fixed `pairing.seed` and the explicit `order`/`pair`/`role` of every run are
recorded. Warmup runs are not samples and must be declared in
`workload.parameters.warmup`.

## Recorded evidence and units

Every run in `samples` records all of the following; `validate()` refuses a
manifest that omits any of them.

| Field | Meaning | Unit / rule |
| --- | --- | --- |
| `workload.id` | Stable workload name | non-empty string |
| `workload.binary_sha256` | Exact benchmark binary | 64 hex characters |
| `workload.source_commit` | Workload source commit | 40 hex characters |
| `workload.driver` | `PhxBringup_build`, both kext SHA-256 values, recorded `sysctl` controls | build >= 1 |
| `workload.parameters` | `iterations`, `warmup`, and any other fixed parameters | `iterations` >= 1, `warmup` >= 0 |
| `correctness.verified` | Workload self-check passed | must be `true` |
| `correctness.mismatches` | Differing bytes/frames | must be `0` |
| `correctness.checks` | Named checks | every value `true` or `0` |
| `cpu_time_ns` | Process user+system CPU time for the run | integer nanoseconds |
| `latency_ns` | Submit-to-completion samples in the run | list of positive integer nanoseconds |
| `thermal_clock.package_temp_c` | Package temperature at the run | degrees Celsius, source in `measurement.thermal_clock` |
| `thermal_clock.gfx_clock_mhz` | GFX clock at the run | MHz |
| `thermal_clock.soc_clock_mhz` | SoC clock at the run | MHz |
| `idle_power` (optional per run) | Idle power adjacent to the run | unit declared in `measurement.idle_power` |
| `order` / `pair` / `role` | Exact sample order and pair membership | contiguous `0..n-1` |

`measurement.idle_power` always declares provenance, even when nothing was
measured:

- `source` is one of `powermetrics`, `wall-meter`, `smu-telemetry`, or `none`.
- `unit` is one of `mW`, `uW`, or `W`.
- If `measured` is `true`, the source must not be `none` and at least one run
  must carry an `idle_power` value. If `measured` is `false`, no run may carry
  one.

Statistics are nearest-rank, matching `tools/build34_present_profile.py`:
P50 = `ordered[(n - 1) // 2]`, P95 = `ordered[ceil(0.95 * n) - 1]`.
The paired delta is `candidate - control`, computed per pair from each run's
latency P50 and from the run's total CPU time. Pooled per-variant P50/P95 are
also reported.

## Manifest

The input is one JSON object with `schema: "phx-event-wait-paired/v1"`. This is
a skeleton, not a result; replace every `<...>` placeholder with measured,
owner-authorized data and add one object per run:

```json
{
  "schema": "phx-event-wait-paired/v1",
  "workload": {
    "id": "phx-event-wait-submit-complete",
    "binary_sha256": "<64 lowercase hex>",
    "source_commit": "<40 lowercase hex>",
    "driver": {
      "PhxBringup_build": 34,
      "PhxBringup_sha256": "<64 lowercase hex>",
      "PhxAccel_sha256": "<64 lowercase hex>",
      "sysctl": {"debug.phx_gpu_ts": 1, "debug.phx_uma_vram": 2, "debug.phx_hang_kills": 0}
    },
    "parameters": {"iterations": 1000, "warmup": 100, "submissions": 8}
  },
  "measurement": {
    "latency_unit": "ns",
    "cpu_time_unit": "ns",
    "idle_power": {"measured": false, "source": "none", "unit": "mW"},
    "thermal_clock": {"source": "powermetrics", "temperature_unit": "celsius", "clock_unit": "MHz"}
  },
  "pairing": {"scheme": "alternating", "seed": 20261209,
              "control": "baseline-poll", "candidate": "completion-hint"},
  "samples": [
    {
      "order": 0, "pair": 0, "role": "control",
      "cpu_time_ns": 1000,
      "latency_ns": [100, 200, 300, 400],
      "correctness": {"verified": true, "mismatches": 0,
                      "checks": {"frames_decoded": true, "mismatched_bytes": 0}},
      "thermal_clock": {"package_temp_c": 50.0, "gfx_clock_mhz": 800, "soc_clock_mhz": 1200}
    }
  ]
}
```

## Running the offline harness

```sh
python3 -B tools/build34_event_wait_benchmark.py --manifest run.json --out result.json
python3 -B tests/test_build34_event_wait_benchmark.py
```

Exit status is `0` for a valid manifest and `2` with a diagnostic on stderr for
any refusal. The result JSON contains the workload identity, correctness roll-up,
CPU and submit-to-completion distributions, idle-power provenance, thermal/clock
summaries, explicit `sample_order`, and the complete input under
`raw_manifest`. The report is deterministic and always states
`offline_harness: true`, `executed_workload: false`.

## What the harness deliberately does not do

The tool uses only the Python standard library (`argparse`, `copy`, `json`,
`math`, `sys`, and `pathlib`).
It does not run the workload, create an I/O Kit client, read or write a sysctl,
invoke `powermetrics` or any power meter, send an SMU message, change clock or
power policy, load or unload a kext, install anything, touch EFI/NVRAM, sleep,
or reboot. It also cannot certify that a manifest is truthful: the owner-present
run must retain its own raw logs, and `raw_manifest` preserves the submitted
evidence for audit.

## Owner-present hardware authorization required

The following must not be performed without the owner physically present and
explicit authorization, with a tested rollback:

1. Building, signing, loading, or unloading the candidate `PhxBringup` /
   `PhxAccel` kexts, including any AuxKC or reboot step.
2. Running the live workload that submits GPU work and waits on
   `waitExactReceipt`, or otherwise executing GPU workloads.
3. Enabling or changing any behavior-affecting `debug.phx_*` control, or sending
   any SMU message or changing clock/power policy.
4. Collecting idle power with `powermetrics` or an external wall meter, and
   recording the associated thermal/clock state.
5. Any EFI/NVRAM edit, sleep/wake, disk/partition change, or installer/rollback
   action.

None of these were performed for Item #39. The deliverable is the offline
harness, its tests, and this methodology. A live measurement remains blocked on
owner-presence authorization above; the expected repository HEAD
`49f928267a90aa16c9b619db66517fc609b05305` was verified before editing.

Keep manifests and result files under a git-ignored `build/` path. Do not commit
machine serials, kext UUIDs from personal machines, raw IORegistry/ACPI/firmware
dumps, or personal EFI configurations.