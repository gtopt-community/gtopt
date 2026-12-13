# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: a ts2gtopt CSV schedule stored by ``--compress-csv auto``
(``lmax.csv.zst``, the 288-row table is >= 4 KiB) solves like the plain
``never`` table.

One year of hourly demand is projected onto the default 12 x 24 horizon
and written as ``Demand/lmax`` of a one-bus case; the compiled gtopt
(HiGHS) solves both cases and the costs and dispatch must agree.
"""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_shared import case_csv
from gtopt_shared import output_reader as orr
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from ts2gtopt.ts2gtopt import convert_timeseries, make_horizon

_NEEDS_GTOPT = pytest.mark.skipif(
    gtopt_binary() is None, reason="compiled gtopt not available (set GTOPT_BIN)"
)

_YEAR = 2023


def _hourly_demand(path: Path) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    idx = pd.date_range(f"{_YEAR}-01-01", periods=8760, freq="h")
    rng = np.random.default_rng(7)
    pd.DataFrame({"datetime": idx, "uid:1": rng.uniform(50, 150, 8760)}).to_csv(
        path, index=False
    )
    return path


def _case(tmp_path: Path, mode: str) -> tuple[Path, Path]:
    """The case JSON and the written ``lmax`` table."""
    case_csv.configure(mode)
    horizon = make_horizon(_YEAR)
    case_dir = tmp_path / mode
    lmax = convert_timeseries(
        [_hourly_demand(tmp_path / "raw" / "lmax.csv")],
        case_dir / "Demand",
        horizon,
        year=_YEAR,
        output_format="csv",
    )["lmax"]
    planning = {
        "options": {
            "input_directory": ".",
            "input_format": "csv",
            "output_format": "csv",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000},
        },
        "simulation": {
            "block_array": [
                {"uid": b["uid"], "duration": b["duration"]} for b in horizon["blocks"]
            ],
            "stage_array": [
                {
                    "uid": s["uid"],
                    "first_block": s["first_block"],
                    "count_block": s["count_block"],
                }
                for s in horizon["stages"]
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ts_zst",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": 1, "gcost": 20.0, "pmax": 120.0},
                {"uid": 2, "name": "g2", "bus": 1, "gcost": 80.0, "pmax": 100.0},
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}],
        },
    }
    path = case_dir / "ts_zst.json"
    path.write_text(json.dumps(planning, indent=1), encoding="utf-8")
    return path, lmax


@_NEEDS_GTOPT
@pytest.mark.integration
def test_auto_and_never_solve_identically(tmp_path: Path) -> None:
    gtopt = gtopt_binary()
    assert gtopt is not None
    auto, lmax_auto = _case(tmp_path, "auto")
    never, lmax_never = _case(tmp_path, "never")
    assert lmax_auto.name == "lmax.csv.zst"
    assert lmax_never.name == "lmax.csv"

    cost_auto = solve_cost(gtopt, auto, tmp_path / "out_auto")
    cost_never = solve_cost(gtopt, never, tmp_path / "out_never")
    assert cost_auto == pytest.approx(cost_never, rel=1e-12)
    assert cost_auto > 0.0

    gen = {
        k: orr.open_results(tmp_path / f"out_{k}").read("Generator/generation_sol")
        for k in ("auto", "never")
    }
    assert gen["auto"] is not None and gen["never"] is not None
    assert gen["auto"].num_rows == gen["never"].num_rows > 0
    assert gen["auto"].equals(gen["never"])
