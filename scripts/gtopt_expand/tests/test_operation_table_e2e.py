# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: an operation table outside the water agreements.

One bus, a hydro unit with a reservoir (no inflow) and a thermal unit, two
stages of 24 h.  The table caps the hydro unit at 30 MW while the lake
starts the stage above 498 hm3 and at 10 MW below.  The first stage takes
30 m3/s x 24 h x 0.0036 = 2.6 hm3 out of 500 hm3, so the second one starts
at 497.4 hm3 and gets the low cap.
"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

_CASE: dict[str, Any] = {
    "options": {
        "method": "sddp",
        "output_format": "csv",
        "output_compression": "uncompressed",
        "output_directory": "results",
        "sddp_options": {"max_iterations": 3},
    },
    "simulation": {
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
        "block_array": [{"uid": 1, "duration": 24}, {"uid": 2, "duration": 24}],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 1},
            {"uid": 2, "first_block": 1, "count_block": 1},
        ],
        "phase_array": [
            {"uid": 1, "first_stage": 0, "count_stage": 1},
            {"uid": 2, "first_stage": 1, "count_stage": 1},
        ],
        "scene_array": [{"uid": 1, "first_scenario": 0, "count_scenario": 1}],
    },
    "system": {
        "name": "operation_table_e2e",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [
            {"uid": 1, "name": "hydro", "bus": "b1", "pmax": 100, "gcost": 0},
            {"uid": 2, "name": "thermal", "bus": "b1", "pmax": 100, "gcost": 50},
        ],
        "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 60}],
        "junction_array": [
            {"uid": 1, "name": "up"},
            {"uid": 2, "name": "down", "drain": True},
        ],
        "waterway_array": [
            {
                "uid": 1,
                "name": "outlet",
                "junction_a": "up",
                "junction_b": "down",
                "fmax": 200,
            }
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": "lake",
                "junction": "up",
                "capacity": 1000,
                "emin": 0,
                "emax": 1000,
                "eini": 500,
            }
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "t1",
                "waterway": "outlet",
                "generator": "hydro",
                "production_factor": 1.0,
            }
        ],
        "operation_table_array": [
            {
                "uid": 1,
                "name": "lake_rule",
                "params": {"threshold": 498, "high": 30, "low": 10},
                "inputs": [{"name": "v", "volume": "lake"}],
                "outputs": [{"name": "cap", "expr": "if(v >= threshold, high, low)"}],
            }
        ],
        "user_constraint_array": [
            {
                "uid": 1,
                "name": "lake_cap",
                "expression": "generator('hydro').generation "
                "<= operation_table('lake_rule').cap",
            }
        ],
    },
}


@pytest.fixture(scope="module", name="gtopt")
def _gtopt_fixture() -> str:
    from plp2gtopt.tests.conftest import (  # pylint: disable=import-outside-toplevel
        _find_gtopt_binary,
    )

    binary = _find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN or build gtopt)")
    return str(binary)


def _run(gtopt: str, folder: Path, case: dict[str, Any]) -> Any:
    (folder / "case.json").write_text(json.dumps(case), encoding="utf-8")
    return subprocess.run(
        [gtopt, "case.json"],
        cwd=folder,
        capture_output=True,
        text=True,
        timeout=300,
        check=False,
    )


def _values(folder: Path, element: str, field: str) -> pd.DataFrame:
    files = sorted((folder / "results" / element).rglob(f"{field}*.csv"))
    assert files, sorted(str(p) for p in (folder / "results").rglob("*"))[:60]
    return pd.concat([pd.read_csv(f) for f in files]).sort_values(["stage", "uid"])


def test_user_constraint_follows_the_table(gtopt: str, tmp_path: Path) -> None:
    res = _run(gtopt, tmp_path, _CASE)
    assert res.returncode == 0, f"{res.stdout}\n{res.stderr}"

    caps = _values(tmp_path, "OperationTable", "cap_sol")
    assert caps["value"].tolist() == pytest.approx([30.0, 10.0])  # MW

    power = _values(tmp_path, "Generator", "generation_sol")
    hydro = power[power["uid"] == 1]["value"].tolist()
    thermal = power[power["uid"] == 2]["value"].tolist()
    assert hydro == pytest.approx([30.0, 10.0])  # MW
    assert thermal == pytest.approx([30.0, 50.0])  # MW


def test_unknown_output_is_an_error(gtopt: str, tmp_path: Path) -> None:
    case = json.loads(json.dumps(_CASE))
    case["system"]["user_constraint_array"][0]["expression"] = (
        "generator('hydro').generation <= operation_table('lake_rule').nothing"
    )
    res = _run(gtopt, tmp_path, case)
    assert res.returncode != 0
    assert "operation_table('lake_rule').nothing" in res.stdout + res.stderr
