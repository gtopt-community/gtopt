# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""SDDP runs of several scenes: capacity, profiles and objective."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_cost_recovery import compute_recovery
from gtopt_cost_recovery.recovery import _Ctx, _installed
from gtopt_cost_recovery.tests.conftest import write_stream
from gtopt_pricing_uplift._data import load_case
from gtopt_private_eval.case_data import load_system

#: capacity built by each scene [MW]
BUILT = {1: 40.0, 2: 80.0}


def _two_scenes(tmp_path: Path, uids: tuple[int, int] = (1, 2), **gen: Any) -> Path:
    """One 10 h block, two scenes of probability 0.25 / 0.75.

    Price 30, cost 10 USD/MWh: a margin of 20 x 10 h = 200 USD/MW, which is
    also the annuity over the horizon (175 200 USD/MW-yr x 10 / 8760 h), so
    every scene breaks even on what it builds.
    """
    rdir = tmp_path / "out"
    rdir.mkdir()
    planning = {
        "options": {"method": "sddp"},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 10}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [
                {"uid": uids[0], "probability_factor": 0.25},
                {"uid": uids[1], "probability_factor": 0.75},
            ],
            "scene_array": [
                {"uid": 1, "first_scenario": 0, "count_scenario": 1},
                {"uid": 2, "first_scenario": 1, "count_scenario": 1},
            ],
        },
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "g",
                    "bus": "b1",
                    "gcost": 10,
                    "expcap": 1,
                    "expmod": 100,
                    "annual_capcost": 175200.0,
                    **gen,
                }
            ],
            "generator_profile_array": [
                {"uid": 1, "name": "p", "generator": "g", "profile": [[[1.0]], [[0.5]]]}
            ],
        },
    }
    (rdir / "planning.json").write_text(json.dumps(planning), encoding="utf-8")
    # expected cost 100 + 300; 70 and 200 are future costs inside them
    (rdir / "solution.csv").write_text(
        "scene,phase,status,obj_value\n1,1,0,100\n1,2,0,70\n2,1,0,300\n2,2,0,200\n",
        encoding="utf-8",
    )
    write_stream(
        rdir, "Bus/balance_dual", [(uids[0], 1, 1, 1, 30.0), (uids[1], 1, 1, 1, 30.0)]
    )
    write_stream(
        rdir,
        "Generator/generation_sol",
        [(uids[0], 1, 1, 1, BUILT[1]), (uids[1], 1, 1, 1, BUILT[2])],
    )
    for scene, mw in BUILT.items():
        for stem, value in (("capainst", mw), ("capacost", 20.0 * mw)):
            write_stream(rdir, f"Generator/{stem}_sol", [(0, 1, 0, 1, value)])
            shard = rdir / "Generator" / f"{stem}_sol_s0_p0.csv"
            shard.rename(shard.with_name(f"{stem}_sol_s{scene}_p1.csv"))
    return rdir


def test_capacity_is_weighted_over_the_scenes(tmp_path: Path) -> None:
    """[regresión] The last scene won: 80 MW, 16 000 USD, a loss of 2 000."""
    rdir = _two_scenes(tmp_path)
    (rec,) = compute_recovery(rdir).projects
    # 0.25 x 40 + 0.75 x 80 = 70 MW at 200 USD/MW
    assert rec.new == pytest.approx(70.0)
    assert rec.capex == pytest.approx(14000.0)
    assert rec.margin == pytest.approx(14000.0)
    assert rec.profit == pytest.approx(0.0, abs=1e-6)
    (proj,) = load_system(rdir).projects
    assert proj.new_mw == pytest.approx(70.0)
    (unit,) = load_system(rdir).units
    assert unit.installed_mw == pytest.approx(70.0)


def test_installed_capacity_of_a_period_is_its_scene(tmp_path: Path) -> None:
    rdir = _two_scenes(tmp_path, uids=(10, 20))
    case = load_case(rdir / "planning.json")
    ctx = _Ctx(case=case, rdir=rdir, social_rate=0.0, stages={}, price={})
    gen = case.planning["system"]["generator_array"][0]
    got = [_installed(ctx, "Generator", gen, case.periods[u][0]) for u in (10, 20)]
    assert got == [40.0, 80.0]


@pytest.mark.parametrize("uids", [(1, 2), (10, 20), (0, 1)])
def test_profiles_follow_the_scenario_position(
    tmp_path: Path, uids: tuple[int, int]
) -> None:
    """[regresión] ``uid - 1`` was the position: uids 10, 20 read the last
    profile twice (100 USD/MW), uids 0, 1 the first one (200 USD/MW)."""
    rdir = _two_scenes(tmp_path, uids=uids)
    (rec,) = compute_recovery(rdir).projects
    # 200 USD/MW x (0.25 x 1.0 + 0.75 x 0.5)
    assert rec.value_per_unit == pytest.approx(125.0)
    (proj,) = load_system(rdir).projects
    assert [row.avail for row in proj.rows] == [1.0, 0.5]


def test_sddp_objective_counts_the_future_cost_once(tmp_path: Path) -> None:
    """[regresión] The rows of every phase were added: 670 USD."""
    rdir = _two_scenes(tmp_path)
    assert compute_recovery(rdir).obj_value == pytest.approx(400.0)
