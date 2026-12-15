#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Time gtopt's pre-solve validators per ``sanity_options.validation_threads``.

Runs ``gtopt`` on each case once per thread count and repetition, stops it
as soon as the bound check has logged (no LP is built or solved), and
prints the median ``validate_planning`` time (``Validation pass:``) and
bound-check time per case and thread count.

Use an optimised build (RelWithDebInfo / Release), never CIFast::

    python tools/bench_validators.py --gtopt build/standalone/gtopt \\
        --synthetic 20000 --synthetic 100000 case_a.json case_b.json

``--synthetic N`` adds a generated case with N generators (N/2 demands,
N/2 lines, N/5 buses, 4 stages of 24 blocks) whose schedules are inline
arrays, so the bound check has work at any size.
"""

from __future__ import annotations

import argparse
import json
import re
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

VALIDATE_RE = re.compile(
    r"Validation pass: (\d+) check families, (\d+) thread\(s\), ([\d.]+) ms"
)
BOUND_RE = re.compile(r"Bound check \([^)]*\):.*?([\d.]+) s(?: \((\d+) thread\(s\)\))?")
LOG_NAME = "logs/gtopt_1.log"


@dataclass
class Sample:
    """One gtopt run: validate_planning and bound-check wall times."""

    validate_ms: float | None
    bound_ms: float | None
    threads: int | None


def parse_log(text: str) -> Sample:
    """Extract the validator timings from a gtopt log."""
    validate_ms = bound_ms = None
    threads = None
    for line in text.splitlines():
        m = VALIDATE_RE.search(line)
        if m:
            validate_ms = float(m.group(3))
            threads = int(m.group(2))
            continue
        m = BOUND_RE.search(line)
        if m:
            bound_ms = float(m.group(1)) * 1000.0
    return Sample(validate_ms=validate_ms, bound_ms=bound_ms, threads=threads)


def synthetic_case(num_gens: int, num_stages: int = 4) -> dict:
    """Build a synthetic planning with ``num_gens`` generators."""
    nbus = max(num_gens // 5, 2)
    stages = [
        {"uid": s + 1, "first_block": s * 24, "count_block": 24, "active": 1}
        for s in range(num_stages)
    ]
    blocks = [{"uid": b + 1, "duration": 1} for b in range(24 * num_stages)]
    gens = [
        {
            "uid": i + 1,
            "name": f"g{i}",
            "bus": f"b{i % nbus}",
            "pmin": 10.0,
            "pmax": [[100.0 + (j % 7) for j in range(24)] for _ in stages],
            "gcost": 20 + i % 13,
            "capacity": 120,
        }
        for i in range(num_gens)
    ]
    demands = [
        {
            "uid": i + 1,
            "name": f"d{i}",
            "bus": f"b{i % nbus}",
            "lmax": [[50.0] * 24 for _ in stages],
        }
        for i in range(num_gens // 2)
    ]
    lines = [
        {
            "uid": i + 1,
            "name": f"l{i}",
            "bus_a": f"b{i % nbus}",
            "bus_b": f"b{(i + 1) % nbus}",
            "reactance": 0.01 + (i % 5) * 0.001,
            "tmax_ab": 200,
            "tmax_ba": 200,
        }
        for i in range(num_gens // 2)
    ]
    return {
        "options": {
            "model_options": {"use_single_bus": False, "demand_fail_cost": 1000}
        },
        "simulation": {
            "block_array": blocks,
            "stage_array": stages,
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": f"synth_{num_gens}",
            "bus_array": [{"uid": i + 1, "name": f"b{i}"} for i in range(nbus)],
            "generator_array": gens,
            "demand_array": demands,
            "line_array": lines,
        },
    }


def run_once(gtopt: Path, case: Path, threads: int, timeout_s: float) -> Sample:
    """Run gtopt until the bound check has logged, then stop it."""
    with tempfile.TemporaryDirectory(prefix="bench-validators-") as tmp:
        log = Path(tmp) / LOG_NAME
        cmd = [
            str(gtopt),
            str(case),
            "-c",
            "--set",
            f"output_directory={tmp}",
            "--set",
            f"sanity_options.validation_threads={threads}",
        ]
        with subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
        ) as proc:
            deadline = time.monotonic() + timeout_s
            while proc.poll() is None and time.monotonic() < deadline:
                if log.exists() and "Bound check (" in log.read_text(errors="replace"):
                    break
                time.sleep(0.05)
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        text = log.read_text(errors="replace") if log.exists() else ""
    return parse_log(text)


def median(values: list[float | None]) -> float | None:
    """Median of the present values, None when there are none."""
    present = [v for v in values if v is not None]
    return statistics.median(present) if present else None


def fmt(value: float | None) -> str:
    """Format a millisecond value for the table."""
    return "-" if value is None else f"{value:.1f}"


def main(argv: list[str] | None = None) -> int:
    """Command-line entry point."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("cases", nargs="*", type=Path, help="planning JSON files")
    ap.add_argument("--gtopt", type=Path, required=True, help="gtopt binary")
    ap.add_argument(
        "--threads",
        default="1,8,0",
        help="comma-separated validation_threads values (default 1,8,0)",
    )
    ap.add_argument("--reps", type=int, default=5, help="repetitions (default 5)")
    ap.add_argument(
        "--synthetic",
        type=int,
        action="append",
        default=[],
        metavar="N",
        help="add a synthetic case with N generators (repeatable)",
    )
    ap.add_argument(
        "--timeout",
        type=float,
        default=600.0,
        help="seconds to wait for the bound check of one run (default 600)",
    )
    args = ap.parse_args(argv)
    thread_list = [int(t) for t in args.threads.split(",") if t.strip()]

    with tempfile.TemporaryDirectory(prefix="bench-validators-cases-") as tmp:
        cases = list(args.cases)
        for n in args.synthetic:
            path = Path(tmp) / f"synth_{n}.json"
            path.write_text(json.dumps(synthetic_case(n)), encoding="utf-8")
            cases.append(path)
        if not cases:
            ap.error("no cases: give case files and/or --synthetic N")

        print("case | threads | validate_planning ms | bound check ms")
        for case in cases:
            for threads in thread_list:
                samples = [
                    run_once(args.gtopt, case, threads, args.timeout)
                    for _ in range(args.reps)
                ]
                used = {s.threads for s in samples if s.threads is not None}
                label = f"{threads} ({','.join(map(str, sorted(used)))})"
                print(
                    f"{case.name} | {label} | "
                    f"{fmt(median([s.validate_ms for s in samples]))} | "
                    f"{fmt(median([s.bound_ms for s in samples]))}",
                    flush=True,
                )
    return 0


if __name__ == "__main__":
    sys.exit(main())
