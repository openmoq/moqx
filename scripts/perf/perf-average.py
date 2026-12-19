#!/usr/bin/env python3
"""perf-average.py — Average repeated runs of one perf case into one results file.

Usage:
    scripts/perf/perf-average.py --output results.json run1.json run2.json [...]

- Metadata and parameters come from the first run.
- Each numeric result is the mean of the runs, or null when a run lacks it.
- `samples` holds each numeric result's per-run values, in argument order.
"""

import argparse
import json
import sys
from pathlib import Path


def is_number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def mean(values: list):
    if not all(is_number(v) for v in values):
        return None
    result = round(sum(values) / len(values), 2)
    return int(result) if result == int(result) else result


def comparable_params(run: dict) -> dict:
    """The run's parameters without the measured client window, which varies."""
    return {k: v for k, v in run["params"].items() if k != "client_window"}


def average(runs: list[dict]) -> dict:
    first = runs[0]
    for run in runs[1:]:
        if comparable_params(run) != comparable_params(first):
            raise ValueError("the runs have different parameters")

    results = dict(first["results"])
    samples = {}
    for key in results:
        values = [run["results"].get(key) for run in runs]
        if any(is_number(v) for v in values):
            samples[key] = values
            results[key] = mean(values)
    results["stats_anomaly"] = any(run["results"].get("stats_anomaly") for run in runs)
    outcomes = [run["results"].get("test_result", "UNKNOWN") for run in runs]
    results["test_result"] = next(
        (o for o in outcomes if not o.startswith("SUCCESS")), outcomes[0]
    )
    return {**first, "results": results, "samples": samples}


def main() -> int:
    parser = argparse.ArgumentParser(description="Average repeated perf runs")
    parser.add_argument("--output", required=True, help="Path of the averaged JSON")
    parser.add_argument("runs", nargs="+", help="Results JSON of each run")
    args = parser.parse_args()

    try:
        merged = average([json.loads(Path(p).read_text()) for p in args.runs])
    except (OSError, ValueError, KeyError) as e:
        print(f"ERROR: cannot average {', '.join(args.runs)}: {e}", file=sys.stderr)
        return 1
    Path(args.output).write_text(json.dumps(merged, indent=2) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
