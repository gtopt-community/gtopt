#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration check: a turbine production factor given as an OperatingMap.

``cases/hydro_head_map`` has one reservoir and one turbine whose
production factor rises with the stored volume, given as an
``OperatingMap`` table on the turbine (design stage 6).
This script solves the case (SDDP) in five variants:

* ``map_taylor``     -- the case as committed (``formulation: taylor``);
* ``rpf_taylor``     -- the same curve as a ``ReservoirProductionFactor``
  (one segment per table interval) under
  ``production_factor_mode = taylor``;
* ``map_iterative``  -- the map with ``formulation: iterative``;
* ``rpf_iterative``  -- the RPF under ``production_factor_mode =
  iterative``;
* ``map_fixed``      -- the map with ``formulation: fixed`` at the
  initial volume.

Checks:

1. every run ends optimal;
2. parity with the RPF path on the same curve: equal objective and equal
   end-of-stage volumes, for ``taylor`` and ``iterative``;
3. reported ratio: ``OperatingMap/ratio_1_sol`` is the committed curve
   evaluated at the reported ``state_1_sol``, block by block.

The stored volume is NOT compared between ``taylor`` and ``iterative``:
the two runs stop at different operating points of a non-convex problem,
so either may hold more water (HiGHS and CPLEX disagree at 12 phases).
The head value itself is a marginal quantity at one operating point; the
C++ tests "taylor gives stored water its head value" check it against the
analytic derivative.

``--phases N`` (N > 3) repeats the three-phase week N/3 times, the larger
integration tier.

Exit 0 = pass, 1 = check failed, 2 = run / input error.
"""

from __future__ import annotations

import argparse
import copy
import csv
import itertools
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
CASE = REPO / "cases" / "hydro_head_map" / "hydro_head_map.json"

OBJ_REL_TOL = 1e-5
VOL_ABS_TOL = 1e-3
RATIO_ABS_TOL = 1e-5


def _segments(points: list[list[float]]) -> list[dict[str, float]]:
    """The RPF segments of a concave (volume, pf) table."""
    return [
        {"volume": v0, "slope": (p1 - p0) / (v1 - v0), "constant": p0}
        for (v0, p0), (v1, p1) in itertools.pairwise(points)
    ]


def _repeat_phases(case: dict, phases: int) -> dict:
    """Repeat the case's stages (and their demand rows) up to ``phases``."""
    out = copy.deepcopy(case)
    sim = out["simulation"]
    base_stages = case["simulation"]["stage_array"]
    per_stage = base_stages[0]["count_block"]
    duration = case["simulation"]["block_array"][0]["duration"]
    sim["block_array"] = [
        {"uid": i + 1, "duration": duration} for i in range(phases * per_stage)
    ]
    sim["stage_array"] = [
        {
            "uid": i + 1,
            "first_block": i * per_stage,
            "count_block": per_stage,
            "chronological": True,
        }
        for i in range(phases)
    ]
    sim["phase_array"] = [
        {"uid": i + 1, "first_stage": i, "count_stage": 1} for i in range(phases)
    ]
    for dem in out["system"]["demand_array"]:
        rows = dem["lmax"]
        dem["lmax"] = [rows[i % len(rows)] for i in range(phases)]
    return out


def variants(case: dict) -> dict[str, dict]:
    """The five variants of the case, by name."""
    system = case["system"]
    the_map = system["operating_map_array"][0]
    points = the_map["points"]
    eini = system["reservoir_array"][0]["eini"]

    def with_map(formulation: str) -> dict:
        c = copy.deepcopy(case)
        m = c["system"]["operating_map_array"][0]
        m["formulation"] = formulation
        if formulation == "fixed":
            m["axes"][0]["reference"] = eini
        return c

    def with_rpf(mode: str) -> dict:
        c = copy.deepcopy(case)
        c["system"].pop("operating_map_array")
        c["system"]["reservoir_production_factor_array"] = [
            {
                "uid": 1,
                "name": "tur1_pf",
                "turbine": the_map["host"],
                "reservoir": system["reservoir_array"][0]["name"],
                "segments": _segments(points),
            }
        ]
        c["options"]["model_options"]["production_factor_mode"] = mode
        return c

    return {
        "map_taylor": with_map("taylor"),
        "rpf_taylor": with_rpf("taylor"),
        "map_iterative": with_map("iterative"),
        "rpf_iterative": with_rpf("iterative"),
        "map_fixed": with_map("fixed"),
    }


def _run(gtopt: str, case: dict, work: Path) -> Path:
    """Solve one variant; the output directory."""
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    path = work / "case.json"
    path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    out = work / "output"
    cmd = [gtopt, str(path), "--output-directory", str(out)]
    proc = subprocess.run(
        cmd, cwd=work, env=dict(os.environ), capture_output=True, text=True, check=False
    )
    (work / "gtopt.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
    if proc.returncode != 0:
        raise RuntimeError(f"gtopt failed (rc {proc.returncode}): see {work}/gtopt.log")
    return out


def _read_rows(path: Path) -> list[dict[str, str]]:
    with path.open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def objective(out: Path) -> tuple[float, bool]:
    """Total objective of ``solution.csv`` and whether every row is optimal."""
    rows = _read_rows(out / "solution.csv")
    total = sum(float(r["obj_value"]) for r in rows)
    optimal = all(r.get("status", "0") == "0" for r in rows)
    return total, optimal


def end_volumes(out: Path) -> list[float]:
    """End-of-stage volume of reservoir uid 1, by stage.

    Any output layout: one ``efin_sol.csv`` or the per-scene /
    per-(scene, phase) files ``efin_sol_s<k>[_p<j>].csv`` of an SDDP run.
    """
    files = sorted((out / "Reservoir").glob("efin_sol*.csv"))
    if not files:
        raise FileNotFoundError(f"no Reservoir/efin_sol*.csv under {out}")
    rows = [r for f in files for r in _read_rows(f)]
    by_stage: dict[int, float] = {}
    for r in rows:
        if r.get("uid") not in ("1", "uid:1"):
            continue
        by_stage[int(r["stage"])] = float(r["value"])
    return [by_stage[k] for k in sorted(by_stage)]


def curve(points: list[list[float]], volume: float) -> float:
    """The concave production-factor table at ``volume``."""
    return min(
        s["constant"] + s["slope"] * (volume - s["volume"]) for s in _segments(points)
    )


def _map_values(out: Path, stem: str) -> dict[tuple[str, str, str], float]:
    """An OperatingMap output of map uid 1 by (scenario, stage, block)."""
    return {
        (r["scenario"], r["stage"], r["block"]): float(r["value"])
        for f in sorted((out / "OperatingMap").glob(f"{stem}*.csv"))
        for r in _read_rows(f)
        if r.get("uid") in ("1", "uid:1")
    }


def ratio_errors(out: Path, points: list[list[float]], name: str) -> list[str]:
    """Blocks whose reported ratio is not the curve at the reported state."""
    ratios = _map_values(out, "ratio_1_sol")
    # Zero volumes are not written: a missing state is 0 hm3.
    states = _map_values(out, "state_1_sol")
    if not ratios:
        return [f"{name}: no OperatingMap/ratio_1_sol output"]
    worst = max(ratios, key=lambda k: abs(ratios[k] - curve(points, states.get(k, 0))))
    volume = states.get(worst, 0.0)
    expected = curve(points, volume)
    if abs(ratios[worst] - expected) <= RATIO_ABS_TOL:
        return []
    message = (
        f"{name}: ratio {ratios[worst]:.6f} != curve {expected:.6f} MW/(m3/s) "
        f"at {volume:.4f} hm3 (scenario, stage, block {worst})"
    )
    return [message]


def check(results: dict[str, tuple[float, bool, list[float]]]) -> list[str]:
    """The failed checks (empty = pass)."""
    errors = []
    for name, (_, optimal, _) in results.items():
        if not optimal:
            errors.append(f"{name}: not optimal")
    for mode in ("taylor", "iterative"):
        obj_m, _, vol_m = results[f"map_{mode}"]
        obj_r, _, vol_r = results[f"rpf_{mode}"]
        if abs(obj_m - obj_r) > OBJ_REL_TOL * max(1.0, abs(obj_r)):
            errors.append(f"{mode}: objective map {obj_m:.6f} != RPF {obj_r:.6f} USD")
        if len(vol_m) != len(vol_r) or any(
            abs(a - b) > VOL_ABS_TOL for a, b in zip(vol_m, vol_r)
        ):
            errors.append(f"{mode}: end volumes map {vol_m} != RPF {vol_r} hm3")
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gtopt", required=True, help="gtopt binary")
    parser.add_argument("--work-dir", required=True, type=Path)
    parser.add_argument("--case", type=Path, default=CASE)
    parser.add_argument("--phases", type=int, default=0)
    args = parser.parse_args(argv)

    try:
        case = json.loads(args.case.read_text(encoding="utf-8"))
        if args.phases > len(case["simulation"]["phase_array"]):
            case = _repeat_phases(case, args.phases)
        points = case["system"]["operating_map_array"][0]["points"]
        results = {}
        errors = []
        for name, variant in variants(case).items():
            out = _run(args.gtopt, variant, args.work_dir / name)
            obj, optimal = objective(out)
            results[name] = (obj, optimal, end_volumes(out))
            if name in ("map_taylor", "map_iterative"):
                errors += ratio_errors(out, points, name)
            print(f"{name:14s} obj {obj:14.4f} USD  efin {results[name][2]} hm3")
    except (OSError, RuntimeError, KeyError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    errors += check(results)
    for e in errors:
        print(f"FAIL {e}", file=sys.stderr)
    if not errors:
        print("hydro_head_map: OK")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
