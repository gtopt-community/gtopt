# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures: a tiny 2-bus, 2-stage, 2-scenario case and synthetic outputs."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pytest

Rows = list[tuple[int, int, int, int, float]]

#: block durations [h]: stage 1 = blocks 1-2, stage 2 = blocks 3-4
DUR = [10.0, 14.0, 10.0, 14.0]
#: LMP per (scenario, block) at bus 2 (bus 1 is 10 $/MWh lower)
LMP = {1: [50.0, 20.0, 60.0, 30.0], 2: [80.0, 40.0, 90.0, 50.0]}


def planning() -> dict[str, Any]:
    """Base planning: thermal at b1, solar donor at b2 (inline pmax)."""
    return {
        "options": {"input_directory": ".", "output_format": "csv"},
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": d} for i, d in enumerate(DUR)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": 2,
                    "month": "december",
                    "discount_factor": 1.0,
                },
                {
                    "uid": 2,
                    "first_block": 2,
                    "count_block": 2,
                    "month": "january",
                    "discount_factor": 0.9,
                },
            ],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.5, "hydrology": 7},
                {"uid": 2, "probability_factor": 0.5, "hydrology": 9},
            ],
        },
        "system": {
            "name": "tiny",
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
            "line_array": [
                {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": 2, "tmax_ab": 50}
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "coal",
                    "bus": 1,
                    "gcost": 30.0,
                    "capacity": 100.0,
                    "type": "thermal",
                },
                {
                    "uid": 2,
                    "name": "pv_old",
                    "bus": 2,
                    "gcost": 0.0,
                    "capacity": 50.0,
                    "pmax": [[0.0, 25.0], [10.0, 40.0]],
                    "type": "solar",
                },
            ],
            "demand_array": [{"uid": 1, "name": "d2", "bus": 2, "lmax": 120.0}],
        },
    }


def write_stream(rdir: Path, cls: str, field: str, rows: Rows) -> None:
    """Write ``<rdir>/<cls>/<field>.csv`` in gtopt's long layout."""
    path = rdir / cls / f"{field}.csv"
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        for r in rows:
            w.writerow(list(r))


def _stage(block: int) -> int:
    return 1 if block <= 2 else 2


def status(lbs: list[float], ubs: list[float], boundary: bool = False) -> dict:
    """A ``solver_status.json`` with the given bound history."""
    hist = []
    for k, (lb, ub) in enumerate(zip(lbs, ubs, strict=True), start=1):
        h: dict[str, Any] = {
            "iteration": k,
            "lower_bound": lb,
            "upper_bound": ub,
            "gap": (ub - lb) / ub,
            "cuts_added": 4,
            "iteration_s": 0.5,
        }
        if boundary:
            h["boundary"] = {"corrected_gap": 0.001}
        hist.append(h)
    return {
        "status": "converged",
        "elapsed_s": 1.5 * len(hist),
        "converged": True,
        "lower_bound": lbs[-1],
        "upper_bound": ubs[-1],
        "gap": hist[-1]["gap"],
        "history": hist,
    }


def write_run(
    rdir: Path,
    plan: dict[str, Any],
    gen: dict[int, list[float]],
    *,
    lmp_shift: float = 0.0,
    load: dict[int, list[float]] | None = None,
    bounds: tuple[list[float], list[float]] = ([90.0, 99.0], [110.0, 100.0]),
) -> Path:
    """Synthetic outputs: generation per uid (same in both scenarios)."""
    rdir.mkdir(parents=True, exist_ok=True)
    (rdir / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    rows: Rows = []
    for s in (1, 2):
        for uid, vals in gen.items():
            rows += [(s, _stage(b), b, uid, v) for b, v in enumerate(vals, start=1)]
    write_stream(rdir, "Generator", "generation_sol", rows)
    rc: Rows = [(s, _stage(b), b, 1, 0.0) for s in (1, 2) for b in range(1, 5)]
    write_stream(rdir, "Generator", "generation_rc", rc)
    prices: Rows = []
    for s, vals in LMP.items():
        for b, v in enumerate(vals, start=1):
            prices.append((s, _stage(b), b, 2, v + lmp_shift))
            prices.append((s, _stage(b), b, 1, v + lmp_shift - 10.0))
    write_stream(rdir, "Bus", "balance_dual", prices)
    if load:
        lrows: Rows = []
        for s in (1, 2):
            for uid, vals in load.items():
                lrows += [
                    (s, _stage(b), b, uid, v) for b, v in enumerate(vals, start=1)
                ]
        write_stream(rdir, "Demand", "load_sol", lrows)
    lbs, ubs = bounds
    (rdir / "solver_status.json").write_text(
        json.dumps(status(lbs, ubs)), encoding="utf-8"
    )
    cuts = rdir / "cuts" / "sddp_cuts.parquet"
    cuts.parent.mkdir(parents=True, exist_ok=True)
    cuts.write_bytes(b"PAR1")
    return rdir


@pytest.fixture
def base_case(tmp_path: Path) -> Path:
    """The base planning written as ``base/case.json`` (+ a data dir)."""
    case = tmp_path / "base"
    case.mkdir()
    (case / "Generator").mkdir()
    (case / "case.json").write_text(json.dumps(planning()), encoding="utf-8")
    return case / "case.json"
