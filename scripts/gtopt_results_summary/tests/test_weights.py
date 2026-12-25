# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Energies, costs and mean prices weighted by hours and probability."""

from __future__ import annotations

import json
import zipfile
from pathlib import Path
from typing import Any

import pytest

from gtopt_results_summary import summarize_output_dict, summarize_results

#: 10 h and 8750 h blocks in stage 1 (one year), 100 h in stage 2; 10 %/yr
PLANNING: dict[str, Any] = {
    "options": {"annual_discount_rate": 0.1},
    "simulation": {
        "block_array": [
            {"uid": 1, "duration": 10},
            {"uid": 2, "duration": 8750},
            {"uid": 3, "duration": 100},
        ],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2},
            {"uid": 2, "first_block": 2, "count_block": 1, "discount_factor": 0.5},
        ],
        # uids that are not positions; 1 : 3 = 0.25 / 0.75
        "scenario_array": [
            {"uid": 10, "probability_factor": 1},
            {"uid": 20, "probability_factor": 3},
        ],
    },
}
_HEAD = "scenario,stage,block,uid,value\n"
TABLES = {
    # MW: 100 for 10 h in both scenarios; 40 (scenario 20) for 100 h
    "Generator/generation_sol": "10,1,1,1,100\n20,1,1,1,100\n20,2,3,1,40\n",
    # reduced costs: no part in the dispatch cost
    "Generator/generation_cost": "10,1,1,1,-7\n20,1,1,1,-7\n20,2,3,1,-7\n",
    "Generator/srmc_sol": "10,1,1,1,20\n20,1,1,1,20\n20,2,3,1,30\n",
    "Demand/load_sol": "10,1,1,1,100\n20,1,1,1,100\n20,2,3,1,40\n",
    "Demand/fail_sol": "10,1,2,1,2\n",
    "Bus/balance_dual": "10,1,1,1,20\n20,1,1,1,20\n20,2,3,1,30\n",
}


def _check(s: dict[str, Any]) -> None:
    assert s["energy_in_mwh"] is True
    # 100 MW x 10 h + 0.75 x 40 MW x 100 h = 1000 + 3000
    assert s["total_generation"] == pytest.approx(4000.0)
    assert s["generation_by_tech"] == {"hydro": pytest.approx(4000.0)}
    assert s["total_load"] == pytest.approx(4000.0)
    # 0.25 x 2 MW x 8750 h
    assert s["total_unserved"] == pytest.approx(4375.0)
    assert s["peak_unserved"] == pytest.approx(2.0)
    # 1000 x 20 + 3000 x 30 x 0.5 / 1.1 (stage 2 starts after one year)
    assert s["total_cost_generation"] == pytest.approx(20000 + 45000 / 1.1)
    # weights 10 h and 75 h: (10 x 20 + 75 x 30) / 85
    assert s["lmp_mean"] == pytest.approx(2450.0 / 85.0)


def _files() -> dict[str, str]:
    out = {f"{stem}_s0.csv": _HEAD + rows for stem, rows in TABLES.items()}
    return {**out, "planning.json": json.dumps(PLANNING)}


def test_totals_of_a_directory(tmp_path: Path) -> None:
    """[regresión] MW were added over blocks and scenarios (240), and the
    generation cost was the sum of the reduced costs (-21)."""
    for name, text in _files().items():
        path = tmp_path / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text, encoding="utf-8")
    _check(summarize_results(tmp_path, tech_map={"1": "hydro"}))


@pytest.mark.parametrize("gui", [True, False])
def test_totals_of_a_zip(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, gui: bool
) -> None:
    """The GUI's parser and the inline one read the planning too."""
    if gui:
        pytest.importorskip("guiservice.app")
    else:
        monkeypatch.setitem(__import__("sys").modules, "guiservice.app", None)
    path = tmp_path / "out.zip"
    with zipfile.ZipFile(path, "w") as zf:
        for name, text in _files().items():
            zf.writestr(f"output/{name}", text)
    _check(summarize_results(path, tech_map={"1": "hydro"}))


def test_wide_tables_and_simulation_rate() -> None:
    """Wide tables; the simulation's own discount rate wins."""
    sim = {**PLANNING["simulation"], "annual_discount_rate": 0.0}
    cols = ["scenario", "stage", "block", "uid:1", "uid:2"]
    s = summarize_output_dict(
        {
            "solution": {},
            "outputs": {
                "Generator/generation_sol": {
                    "columns": cols,
                    "data": [[10, 1, 1, 8.0, 4.0], [20, 2, 3, 0.0, 4.0]],
                },
                "Generator/srmc_sol": {
                    "columns": cols,
                    "data": [[10, 1, 1, 5.0, 10.0], [20, 2, 3, 5.0, 10.0]],
                },
                "Bus/balance_dual": {"columns": cols, "data": [[30, 1, 1, 1.0, 2.0]]},
            },
            "planning": {**PLANNING, "simulation": sim},
        }
    )
    # 0.25 x 12 MW x 10 h + 0.75 x 4 MW x 100 h
    assert s["total_generation"] == pytest.approx(330.0)
    # 2.5 h x (8 x 5 + 4 x 10) + 75 h x 4 x 10 x 0.5 (user factor, 0 %/yr)
    assert s["total_cost_generation"] == pytest.approx(200.0 + 1500.0)
    # scenario 30 is not in the case: no weight, no mean
    assert s["lmp_mean"] is None
