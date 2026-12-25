# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--ralco-budget-spill``: the lake's spill in the PCP daily budget."""

from __future__ import annotations

import copy
import csv
import json
import logging
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.built_gtopt import resolve_built_gtopt
from plexos2gtopt._ralco_budget import apply_ralco_budget_spill
from plexos2gtopt import main as plexos_main

_PF = 1.5


def _system(**reservoir: Any) -> dict[str, Any]:
    """Lake -> turbine -> sea with a 2-hour day and a 150 MWh budget."""
    return {
        "name": "ralco",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": [[100.0] * 2]}],
        "generator_array": [
            {"uid": 1, "name": "RALCO_U1", "bus": "b1", "pmax": 300.0, "gcost": 0},
            {"uid": 2, "name": "th", "bus": "b1", "pmax": 300.0, "gcost": 50.0},
        ],
        "junction_array": [
            {"uid": 1, "name": "RALCO"},
            {"uid": 2, "name": "sea", "drain": True},
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": "RALCO",
                "junction": "RALCO",
                "eini": 10.0,
                "emin": 0.0,
                "emax": 100.0,
                "spillway_cost": 0.0,
                "spillway_capacity": 500.0,
                **reservoir,
            }
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "turbine_RALCO_U1",
                "generator": "RALCO_U1",
                "main_reservoir": "RALCO",
                "junction_a": "RALCO",
                "junction_b": "sea",
                "production_factor": _PF,
            }
        ],
        "user_constraint_array": [
            {
                "uid": 1,
                "name": "RALCOramp_max_e1",
                "expression": '1 * generator("RALCO_U1").generation <= 150',
                "constraint_type": "energy",
                "daily_sum": True,
            },
            {
                "uid": 2,
                "name": "CANUTILLARreserve",
                "expression": '1 * generator("RALCO_U1").generation <= 4120',
                "constraint_type": "energy",
                "daily_sum": True,
            },
        ],
    }


def test_spill_joins_only_the_ralco_rows() -> None:
    system = _system()
    system["waterway_array"] = [
        {"name": "Vert_RALCO", "junction_a": "RALCO", "junction_b": "sea"},
        {"name": "Vert_shut", "junction_a": "RALCO", "junction_b": "sea", "fmax": 0},
        {"name": "Vert_other", "junction_a": "sea", "junction_b": "RALCO"},
        {"name": "Caudal_Eco_Ralco", "junction_a": "RALCO", "junction_b": "sea"},
    ]
    other = copy.deepcopy(system["user_constraint_array"][1])
    assert apply_ralco_budget_spill(system) == ["RALCOramp_max_e1"]
    rows = system["user_constraint_array"]
    assert rows[0]["expression"] == (
        '1 * generator("RALCO_U1").generation + 1.5 * reservoir("RALCO").spill'
        ' + 1.5 * waterway("Vert_RALCO").flow <= 150'
    )
    assert "spill counted" in rows[0]["description"]
    assert rows[1] == other


def test_factor_is_the_mean_of_the_row_units() -> None:
    system = _system()
    system["turbine_array"].append(
        {**system["turbine_array"][0], "generator": "RALCO_U2"}
        | {"production_factor": [[1.7, 1.7]]}
    )
    row = system["user_constraint_array"][0]
    row["expression"] = (
        '1 * generator("RALCO_U1").generation + '
        '1 * generator("RALCO_U2").generation <= 150'
    )
    apply_ralco_budget_spill(system)
    assert ' + 1.6 * reservoir("RALCO").spill <= 150' in row["expression"]


@pytest.mark.parametrize(
    "change",
    [
        {"spillway_capacity": 0.0},
        {"spillway_cost": None},
        {"name": "OTHER"},
    ],
)
def test_no_spill_route_leaves_the_row(
    change: dict[str, Any], caplog: pytest.LogCaptureFixture
) -> None:
    system = _system(**change)
    before = copy.deepcopy(system)
    with caplog.at_level(logging.WARNING):
        assert not apply_ralco_budget_spill(system)
    assert system == before
    assert "row unchanged" in caplog.text


def test_case_without_the_rows_warns(caplog: pytest.LogCaptureFixture) -> None:
    system = _system()
    system["user_constraint_array"][0]["daily_sum"] = False
    system["user_constraint_array"].append(
        {"name": "RALCOramp_max_e9", "daily_sum": True, "expression": "x >= 1"}
    )
    with caplog.at_level(logging.WARNING):
        assert not apply_ralco_budget_spill(system)
    assert "no RALCOramp_max_* row" in caplog.text


@pytest.mark.parametrize(
    ("flags", "on"), [([], False), (["--ralco-budget-spill"], True)]
)
def test_cli_flag_reaches_the_converter(
    flags: list[str],
    on: bool,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    seen: dict[str, Any] = {}

    def fake(options: dict[str, Any]) -> int:
        seen.update(options)
        return 0

    monkeypatch.setattr(plexos_main, "convert_plexos_bundle", fake)
    bundle = tmp_path / "bundle"
    bundle.mkdir()
    plexos_main.main([str(bundle), "-o", str(tmp_path / "out"), *flags])
    assert seen["ralco_budget_spill"] is on


def _solve(system: dict[str, Any], tmp_path: Path, inflow: float) -> tuple[float, int]:
    """(turbine energy [MWh], return code) of a 2-hour day at the full lake."""
    gtopt = resolve_built_gtopt()
    if gtopt is None:
        pytest.skip("no compiled gtopt")
    system["flow_array"] = [
        {
            "uid": 1,
            "name": "in",
            "direction": 1,
            "junction": "RALCO",
            "discharge": inflow,
        }
    ]
    case = {
        "options": {
            "output_directory": str(tmp_path / "out"),
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000},
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2, "chronological": True}
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": system,
    }
    tmp_path.mkdir(parents=True, exist_ok=True)
    path = tmp_path / "case.json"
    path.write_text(json.dumps(case), encoding="utf-8")
    run = subprocess.run(
        [str(gtopt), str(path)], cwd=tmp_path, capture_output=True, check=False
    )
    files = list((tmp_path / "out" / "Generator").glob("generation_sol*.csv"))
    energy = 0.0
    for file in files:
        with file.open(encoding="utf-8") as fh:
            energy += sum(
                float(r["value"]) for r in csv.DictReader(fh) if r["uid"] == "1"
            )
    return energy, run.returncode


@pytest.mark.integration
def test_forced_spill_uses_up_the_budget(tmp_path: Path) -> None:
    """A full lake must release 60 m³/s: 180 MWh of water in two hours.

    On the generation alone the 150 MWh budget is met by spilling the rest;
    with the spill counted the same water exceeds it: no feasible day.
    With 40 m³/s (120 MWh) both forms are feasible and turbine it all.
    """
    full = {"eini": 100.0, "efin": 100.0}
    energy, code = _solve(_system(**full), tmp_path / "a", 60.0)
    assert code == 0
    assert energy == pytest.approx(150.0)

    counted = _system(**full)
    assert apply_ralco_budget_spill(counted)
    assert _solve(copy.deepcopy(counted), tmp_path / "b", 60.0)[1] != 0
    energy, code = _solve(counted, tmp_path / "c", 40.0)
    assert code == 0
    assert energy == pytest.approx(120.0)
