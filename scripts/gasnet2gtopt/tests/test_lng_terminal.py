# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LNG regasification sources: a tank becomes an attached LngTerminal."""

from __future__ import annotations

import copy
import logging
from typing import Any

import pytest

from gasnet2gtopt.common import LNG_REGAS_FACTOR, BuildOptions, is_lng_tank
from gasnet2gtopt.legacy import build_legacy
from gasnet2gtopt.native import build_native

from .conftest import load_case


def _desc() -> dict[str, Any]:
    return load_case("lng_tank")


def _source(desc: dict[str, Any], name: str) -> dict[str, Any]:
    return next(s for s in desc["gas_network"]["gas_source_array"] if s["name"] == name)


def _system(desc: dict[str, Any]) -> dict[str, Any]:
    planning, _ = build_native(desc, BuildOptions(nblocks=24))
    return planning["system"]


def test_is_lng_tank() -> None:
    assert is_lng_tank({"type": "lng_regas", "tank": {"emax": 1}})
    assert not is_lng_tank({"type": "lng_regas"})
    assert not is_lng_tank({"type": "lng_regas", "tank": 5})
    assert not is_lng_tank({"type": "field", "tank": {"emax": 1}})


def test_tank_source_becomes_an_attached_terminal() -> None:
    planning, meta = build_native(_desc(), BuildOptions(nblocks=24))
    sysd = planning["system"]
    # the tank is no GasSupply: only the pipeline import is left
    assert [s["name"] for s in sysd["gas_supply_array"]] == ["PIPE"]
    (term,) = sysd["lng_terminal_array"]
    assert term == {
        "uid": 1,
        "name": "GNL",
        "gas_node": "TERM",
        "regas_factor": 0.6,
        "use_state_variable": True,
        "emin": 0,
        "emax": 10000,
        "eini": 2000,
        "annual_standing_loss": 0,
        # 120 km³/h of gas = 200 m³/h of LNG
        "sendout_max": pytest.approx(200.0),
    }
    assert meta["lng_terminals"] == {"GNL": 1}


def test_cargo_price_and_explicit_tank_fields() -> None:
    desc = _desc()
    src = _source(desc, "GNL")
    src["cost"] = 300.0  # $/km³ of gas
    src["tank"].pop("regas_factor")
    src["tank"].update({"delivery": 6000, "delivery_mode": "arrival"})
    (term,) = _system(desc)["lng_terminal_array"]
    assert term["regas_factor"] == LNG_REGAS_FACTOR
    # the gas is paid on the ship: 300 $/km³ · 0.6 km³/m³
    assert term["delivery_cost"] == pytest.approx(180.0)
    assert term["delivery"] == 6000
    assert term["delivery_mode"] == "arrival"

    src["tank"].update({"sendout_max": 150.0, "delivery_cost": 170.0})
    (term,) = _system(desc)["lng_terminal_array"]
    assert term["sendout_max"] == 150.0
    assert term["delivery_cost"] == 170.0


def test_profile_fmax_sets_the_peak_sendout() -> None:
    desc = _desc()
    desc["profiles"] = {"regas": [60.0] * 12 + [120.0] * 12}
    _source(desc, "GNL")["fmax"] = "regas"
    (term,) = _system(desc)["lng_terminal_array"]
    assert term["sendout_max"] == pytest.approx(120.0 / 0.6)


def test_source_without_tank_stays_a_supply(caplog: pytest.LogCaptureFixture) -> None:
    desc = _desc()
    _source(desc, "GNL").pop("tank")
    with caplog.at_level(logging.WARNING, logger="gasnet2gtopt"):
        sysd = _system(desc)
    assert "lng_terminal_array" not in sysd
    regas = next(s for s in sysd["gas_supply_array"] if s["name"] == "GNL")
    assert regas["type"] == "lng_regas"
    assert regas["gas_node"] == "TERM"
    assert "GNL has no tank data" in caplog.text


@pytest.mark.parametrize(
    ("edit", "match"),
    [
        (lambda s: s["tank"].pop("emax"), "tank needs emax"),
        (lambda s: s.update({"volume": 1000.0}), "exclusive"),
        (lambda s: s["tank"].update({"regas_factor": 0.0}), "regas_factor"),
    ],
)
def test_bad_tank_data(edit: Any, match: str) -> None:
    desc = copy.deepcopy(_desc())
    edit(_source(desc, "GNL"))
    with pytest.raises(ValueError, match=match):
        _system(desc)


def test_legacy_rejects_a_tank() -> None:
    with pytest.raises(NotImplementedError, match="native only"):
        build_legacy(_desc(), BuildOptions(nblocks=24))


def test_legacy_keeps_a_tankless_lng_supply() -> None:
    desc = _desc()
    _source(desc, "GNL").pop("tank")
    planning, _ = build_legacy(desc, BuildOptions(nblocks=24))
    names = [d["name"] for d in planning["system"]["decision_variable_array"]]
    assert "src_GNL" in names


def test_surplus_outlet_fields_pass_through() -> None:
    """The gas-side flare / reroute fields reach the LngTerminal."""
    desc = _desc()
    src = _source(desc, "GNL")
    src["tank"].update(
        {"surplus_mode": "flare", "flare_cost": 2.0, "flare_capacity": 30.0}
    )
    (term,) = _system(desc)["lng_terminal_array"]
    assert term["surplus_mode"] == "flare"
    assert term["flare_cost"] == 2.0 and term["flare_capacity"] == 30.0
    assert "spillway_cost" not in term


def test_legacy_spillway_cost_becomes_the_gas_side_flare() -> None:
    """``tank.spillway_cost`` [$/m³ LNG] is no LngTerminal field any more:
    it becomes ``surplus_mode = flare`` at ``spillway_cost / regas_factor``
    [$/km³ of gas], never a field gtopt rejects."""
    desc = _desc()
    src = _source(desc, "GNL")
    src["tank"]["spillway_cost"] = 1.2
    (term,) = _system(desc)["lng_terminal_array"]
    assert "spillway_cost" not in term
    assert term["surplus_mode"] == "flare"
    assert term["flare_cost"] == pytest.approx(1.2 / 0.6)
    src["tank"]["surplus_mode"] = "hard"
    with pytest.raises(ValueError, match="spillway_cost"):
        _system(desc)
