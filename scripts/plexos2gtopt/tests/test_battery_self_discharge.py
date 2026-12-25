# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--battery-self-discharge``."""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.battery_loss import LITHIUM_ANNUAL_STANDING_LOSS
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from plexos2gtopt._battery_self_discharge import apply_battery_self_discharge
from plexos2gtopt.entities import BatterySpec
from plexos2gtopt.gtopt_writer import build_battery_array
from plexos2gtopt.main import make_parser


def _spec(oid: int, name: str, loss: float | None, kind: str = "") -> BatterySpec:
    return BatterySpec(
        object_id=oid,
        name=name,
        bus_name="b",
        emax=10.0,
        eini=10.0,
        annual_standing_loss=loss,
        storage_type=kind,
    )


SPECS = (
    _spec(1, "LI", None),
    _spec(2, "ZERO", 0.0),
    _spec(3, "PHS", 0.0, "pumped_hydro"),
    _spec(4, "RATE", 0.876),
)
HOLD = {"name": "R", "expression": '1 * battery("LI").energy >= 10'}


def _planning(mode: str, n_stages: int = 1) -> dict[str, Any]:
    n = 24 // n_stages
    bats = build_battery_array(SPECS, self_discharge=mode)
    for b in bats:
        b["daily_cycle"] = False
        b["pmax_charge"] = [[5.0 if s else 0.0] * n for s in range(n_stages)]
    return {
        "system": {"battery_array": bats},
        "simulation": {
            "block_array": [{"duration": 1.0}] * 24,
            "stage_array": [
                {"first_block": s * n, "count_block": n} for s in range(n_stages)
            ],
        },
    }


def _loss(planning: dict[str, Any]) -> dict[str, Any]:
    return {
        b["name"]: b.get("annual_standing_loss", "default")
        for b in planning["system"]["battery_array"]
    }


def test_lithium_leaves_gtopt_default_and_keeps_shipped_rates() -> None:
    planning = _planning("lithium")
    rep = apply_battery_self_discharge(planning, SPECS, [])
    assert _loss(planning) == {"LI": "default", "ZERO": 0.0, "PHS": 0.0, "RATE": 0.876}
    assert rep["lithium"] == ["LI"]
    assert rep["plexos_rate"] == {"PHS": 0.0, "RATE": 0.876, "ZERO": 0.0}


def test_plexos_mode_is_lossless() -> None:
    planning = _planning("plexos")
    rep = apply_battery_self_discharge(planning, SPECS, [HOLD], mode="plexos")
    assert _loss(planning)["LI"] == 0.0
    assert rep["plexos_default"] == ["LI"]
    with pytest.raises(ValueError, match="self-discharge mode"):
        apply_battery_self_discharge(planning, SPECS, [], mode="x")
    empty = apply_battery_self_discharge({**planning, "system": {}}, (), [])
    assert not empty["lithium"] and not empty["plexos_rate"]


def test_held_soc_keeps_zero_with_a_warning(caplog: pytest.LogCaptureFixture) -> None:
    planning = _planning("lithium")
    with caplog.at_level(logging.WARNING):
        rep = apply_battery_self_discharge(planning, SPECS, [HOLD])
    assert _loss(planning)["LI"] == 0.0
    assert rep["soc_hold"] == [{"name": "LI", "blocks": "1-24", "stages": [1]}]
    assert not rep["lithium"]
    assert "battery LI" in caplog.text and "1-24" in caplog.text


def test_held_soc_per_stage() -> None:
    planning = _planning("lithium", n_stages=2)
    apply_battery_self_discharge(planning, SPECS, [HOLD])
    assert _loss(planning)["LI"] == [0.0, LITHIUM_ANNUAL_STANDING_LOSS]


def test_cli() -> None:
    parser = make_parser()
    assert parser.parse_args([]).battery_self_discharge == "lithium"
    args = parser.parse_args(["--battery-self-discharge", "plexos"])
    assert args.battery_self_discharge == "plexos"


@pytest.mark.skipif(gtopt_binary() is None, reason="needs a compiled gtopt")
@pytest.mark.integration
def test_held_soc_is_feasible_only_with_the_exception(tmp_path: Path) -> None:
    """gtopt itself: SoC >= Capacity without charge, 24 h."""
    binary = gtopt_binary()
    assert binary is not None
    planning = _planning("lithium")
    planning["system"] |= {
        "name": "hold",
        "bus_array": [{"uid": 1, "name": "b"}],
        "generator_array": [
            {"uid": 1, "name": "g", "bus": "b", "pmin": 0, "pmax": 50, "gcost": 10}
        ],
        "demand_array": [{"uid": 1, "name": "d", "bus": "b", "lmax": 20}],
        "battery_array": [
            {**planning["system"]["battery_array"][0], "use_state_variable": True}
        ],
        "user_constraint_array": [{"uid": 1, **HOLD}],
    }
    planning["simulation"] = {
        "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(24)],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }
    planning["options"] = {"model_options": {"use_single_bus": True}}
    case = tmp_path / "hold.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    with pytest.raises(RuntimeError, match="gtopt failed"):
        solve_cost(binary, case, tmp_path / "bad")
    apply_battery_self_discharge(planning, SPECS, [HOLD])
    case.write_text(json.dumps(planning), encoding="utf-8")
    assert solve_cost(binary, case, tmp_path / "ok") == pytest.approx(24 * 20 * 10.0)
