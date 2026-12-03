#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Large-case check of ``model_options.battery_flow_mode = single``.

Runs one external case twice -- every battery split, and the global
option ``single`` with a per-battery ``flow_mode = split`` override on the
batteries that use a split-only feature (source_generator, commitment,
reserves, ...) -- and checks that

* both runs finish and agree on the objective (``--compare``):

  - ``objective`` (default): the total objective of ``solution.csv``
    within ``--rel-tol`` (the single-flow model is exact at
    non-negative prices);
  - ``first-phase`` (SDDP): the first forward-pass opex of phase 1 of
    every scene within ``--rel-tol``.  Phase 1 is the only LP that both
    runs solve from the same state with the same (empty) cut set: from
    there on, alternative optima (degenerate end states at zero prices)
    send the two runs along different trajectories, so after a few
    iterations of a non-converged SDDP the totals differ by path, not by
    model; the totals and the bounds are printed for information,

* the single run reports no priced energy spill
  (``single-flow relaxation spills energy``; spills at a zero bus price
  are degenerate and only logged at info level),
* the single run has fewer LP columns than the split run when the log
  reports the LP size.

The case JSON is copied into ``--work-dir`` (with an absolute
``input_directory``) so the case checkout is never written to.

Exit 0 = pass, 1 = check failed, 2 = run / input error.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

# Battery fields that the single-flow model rejects (validate_planning.cpp,
# check_battery_flow_mode); a battery with any of them stays split.
SPLIT_ONLY_FIELDS = (
    "source_generator",
    "commitment",
    "max_cycles_day",
    "energy_power_ratio",
    "storage_integration",
)
SPLIT_ONLY_PREFIXES = ("reserve_", "power_")
NONZERO_FIELDS = ("pmin_charge", "pmin_discharge", "charge_cost", "discharge_cost")
SPILL_MARK = "single-flow relaxation spills energy"


def _is_zero(value: Any) -> bool:
    return isinstance(value, (int, float)) and value == 0


def needs_split(battery: dict[str, Any]) -> bool:
    """True when ``battery`` uses a feature the single-flow model rejects."""
    for key, value in battery.items():
        if value is None:
            continue
        if key in SPLIT_ONLY_FIELDS or key.startswith(SPLIT_ONLY_PREFIXES):
            return True
        if key in NONZERO_FIELDS and not _is_zero(value):
            return True
    return False


def make_variant(
    case: dict[str, Any], case_dir: Path, mode: str
) -> tuple[dict[str, Any], int]:
    """Return the case for ``mode`` and the number of single batteries."""
    out = json.loads(json.dumps(case))
    options = out.setdefault("options", {})
    input_dir = Path(options.get("input_directory", "."))
    if not input_dir.is_absolute():
        options["input_directory"] = str((case_dir / input_dir).resolve())
    options.setdefault("model_options", {})["battery_flow_mode"] = mode
    n_single = 0
    for battery in out.get("system", {}).get("battery_array", []):
        battery.pop("flow_mode", None)
        if mode == "single":
            if needs_split(battery):
                battery["flow_mode"] = "split"
            else:
                n_single += 1
    return out, n_single


def read_objective(out_dir: Path) -> float:
    with (out_dir / "solution.csv").open(newline="") as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        raise ValueError(f"{out_dir}/solution.csv has no rows")
    return sum(float(r["obj_value"]) for r in rows)


FWD_P1 = re.compile(r"SDDP Forward \[i1 s(\d+) p1\]: opex=([-+0-9.eE]+)([kMGT]?)")
SI = {"": 1.0, "k": 1e3, "M": 1e6, "G": 1e9, "T": 1e12}
SIM = re.compile(r"SDDP Sim \[i\d+\]: done.*?ub=(\S+) lb=(\S+)")


def first_phase_opex(log: str) -> dict[int, tuple[float, float]]:
    """Scene -> (opex, print resolution) of the first forward phase 1."""
    out: dict[int, tuple[float, float]] = {}
    for scene, num, suffix in FWD_P1.findall(log):
        if int(scene) in out:
            continue
        mant = num.split("e")[0].split("E")[0]
        decimals = len(mant.split(".")[1]) if "." in mant else 0
        unit = SI[suffix]
        out[int(scene)] = (float(num) * unit, 10.0**-decimals * unit)
    return out


def compare_first_phase(log_split: str, log_single: str, rel_tol: float) -> bool:
    a, b = first_phase_opex(log_split), first_phase_opex(log_single)
    if not a or set(a) != set(b):
        print("FAIL: no matching 'SDDP Forward [i1 sN p1]' opex lines")
        return False
    ok = True
    for scene in sorted(a):
        (va, ra), (vb, rb) = a[scene], b[scene]
        bound = rel_tol * max(1.0, abs(va)) + max(ra, rb)
        print(f"scene {scene} phase 1 opex split {va:.10g} single {vb:.10g}")
        if abs(va - vb) > bound:
            print(f"FAIL: scene {scene} phase 1 differs by more than {bound:g}")
            ok = False
    return ok


def lp_size(log: str) -> tuple[int | None, int | None]:
    cols = re.search(r"LP variables\s*:\s*(\d+)", log)
    rows = re.search(r"LP constraints\s*:\s*(\d+)", log)
    return (
        int(cols.group(1)) if cols else None,
        int(rows.group(1)) if rows else None,
    )


def run_mode(
    gtopt: str,
    case: dict[str, Any],
    case_dir: Path,
    work: Path,
    mode: str,
    extra: list[str],
) -> tuple[float, str, int]:
    variant, n_single = make_variant(case, case_dir, mode)
    mode_dir = work / mode
    mode_dir.mkdir(parents=True, exist_ok=True)
    json_path = mode_dir / "case.json"
    json_path.write_text(json.dumps(variant))
    out_dir = mode_dir / "output"
    cmd = [gtopt, str(json_path), "--output-directory", str(out_dir), *extra]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    log = proc.stdout + proc.stderr
    # Off a terminal the info log (LP size, warnings) goes to logs/*.log.
    for path in sorted((out_dir / "logs").glob("*.log")):
        log += path.read_text(errors="replace")
    (mode_dir / "gtopt.log").write_text(log)
    if proc.returncode != 0:
        raise RuntimeError(f"gtopt ({mode}) exit {proc.returncode}:\n{log[-4000:]}")
    return read_objective(out_dir), log, n_single


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gtopt", required=True)
    parser.add_argument("--case-json", required=True, type=Path)
    parser.add_argument("--work-dir", required=True, type=Path)
    parser.add_argument("--rel-tol", type=float, default=1e-6)
    parser.add_argument(
        "--compare", choices=("objective", "first-phase"), default="objective"
    )
    parser.add_argument(
        "--extra", action="append", default=[], help="extra gtopt argument"
    )
    args = parser.parse_args(argv)

    case_json = args.case_json.resolve()
    try:
        case = json.loads(case_json.read_text())
        obj_split, log_split, _ = run_mode(
            args.gtopt, case, case_json.parent, args.work_dir, "split", args.extra
        )
        obj_single, log_single, n_single = run_mode(
            args.gtopt, case, case_json.parent, args.work_dir, "single", args.extra
        )
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    n_bat = len(case.get("system", {}).get("battery_array", []))
    print(f"batteries: {n_bat}, single-flow: {n_single}")
    failed = False
    if n_single == 0:
        print("FAIL: no battery qualifies for the single-flow model")
        failed = True
    rel = abs(obj_split - obj_single) / max(1.0, abs(obj_split))
    print(f"objective split {obj_split:.10g} single {obj_single:.10g} rel {rel:.3e}")
    for name, log in (("split", log_split), ("single", log_single)):
        bounds = SIM.findall(log)
        if bounds:
            print(f"{name} final simulation ub={bounds[-1][0]} lb={bounds[-1][1]}")
    if args.compare == "first-phase":
        failed |= not compare_first_phase(log_split, log_single, args.rel_tol)
    elif rel > args.rel_tol:
        print(f"FAIL: objective difference above {args.rel_tol:g}")
        failed = True
    if SPILL_MARK in log_single:
        print("FAIL: the single run reports an energy spill")
        failed = True
    (c_split, r_split), (c_single, r_single) = lp_size(log_split), lp_size(log_single)
    if None not in (c_split, r_split, c_single, r_single):
        print(
            f"LP split {c_split} cols / {r_split} rows, single {c_single} cols / "
            f"{r_single} rows: -{c_split - c_single} cols, -{r_split - r_single} rows"
        )
        if c_single >= c_split:
            print("FAIL: the single run has no fewer columns")
            failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
