# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Agreement penalties are reported apart from the operating cost."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_results_summary import summarize_results

from .test_weights import _HEAD, PLANNING, TABLES

#: Stage 1 has the blocks of 10 h and 8750 h, stage 2 the one of 100 h.
_RIGHTS: list[dict[str, Any]] = [
    # shortfall price per [stage][block]
    {"uid": 1, "name": "cut", "target": 5, "fcost": [[2.0, 0.0], [4.0]]},
    # usage price
    {"uid": 2, "name": "used", "target": 0, "uvalue": -10.0},
    # judged on its stage mean: 8760 h of 1 m3/s needed
    {"uid": 3, "name": "mean", "target": [1, 0], "fcost": 1.0, "use_average": True},
    # hard requirement: no price, the curve is fmax
    {"uid": 4, "name": "maule_resolucion_105", "fmax": [[6, 0], [0]]},
    {"uid": 5, "name": "free", "fmax": 9},
    {"uid": 6, "name": "in_a_file", "target": "file", "fcost": 1.0},
]
#: Zero flows have no row in the output.
_FLOW = (
    "10,1,1,1,5\n20,1,1,1,3\n10,2,3,1,5\n20,2,3,1,5\n"
    "10,2,3,2,2\n"
    "10,1,2,3,1.0011428571428572\n20,1,2,3,1.0011428571428572\n"
    "10,1,1,4,6\n20,1,1,4,2\n"
    "10,1,1,5,3\n"
)


def _case(tmp_path: Path, rights: list[dict[str, Any]] | None, flow: str) -> Path:
    planning = {**PLANNING}
    if rights is not None:
        planning["system"] = {"flow_right_array": rights}
    (tmp_path / "planning.json").write_text(json.dumps(planning), encoding="utf-8")
    for stem, rows in {**TABLES, "FlowRight/flow_sol": flow}.items():
        path = tmp_path / f"{stem}_s0.csv"
        path.parent.mkdir(exist_ok=True)
        path.write_text(_HEAD + rows, encoding="utf-8")
    return tmp_path


def test_penalties_and_missing_water(tmp_path: Path) -> None:
    s = summarize_results(_case(tmp_path, _RIGHTS, _FLOW))
    # cut: 0.75 x 2 m3/s x 10 h x 2; used: 0.25 x 2 x 100 h x 10 x discount
    assert s["water_right_penalties"] == {
        "cut": pytest.approx(30.0),
        "used": pytest.approx(500.0 * 0.5 / 1.1),
    }
    assert s["total_water_right_penalty"] == pytest.approx(30.0 + 250.0 / 1.1)
    missing = s["water_right_undelivered_hm3"]
    assert missing["maule_resolucion_105"] == pytest.approx(0.75 * 4 * 10 * 0.0036)
    # the unpriced block of the 8750 h still counts as missing water
    assert missing["cut"] == pytest.approx((0.75 * 20 + 5 * 8750) * 0.0036)
    assert set(missing) == {"cut", "maule_resolucion_105"}
    # the operating cost does not hold them
    assert s["total_cost_generation"] == pytest.approx(20000 + 45000 / 1.1)


@pytest.mark.parametrize("rights", [None, []])
def test_case_without_rights(tmp_path: Path, rights: Any) -> None:
    s = summarize_results(_case(tmp_path, rights, _FLOW))
    assert not s["water_right_penalties"]
    assert s["total_water_right_penalty"] == 0.0


def test_open_last_stage(tmp_path: Path) -> None:
    """``count_block`` -1 runs to the last block."""
    case = _case(tmp_path, _RIGHTS[:1], _FLOW)
    doc = json.loads((case / "planning.json").read_text(encoding="utf-8"))
    doc["simulation"]["stage_array"][1]["count_block"] = -1
    (case / "planning.json").write_text(json.dumps(doc), encoding="utf-8")
    s = summarize_results(case)
    assert s["water_right_penalties"]["cut"] == pytest.approx(30.0)
