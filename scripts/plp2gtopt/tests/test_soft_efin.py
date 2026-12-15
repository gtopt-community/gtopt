"""``--soft-efin`` (hard_first): only the efin target becomes soft.

``JunctionWriter._apply_soft_efin`` prices the efin shortfall at
``VOLL x energy factor`` (USD/hm3) and leaves the plpmanem ``emin``
schedule and the plpminembh floors alone.
"""

from __future__ import annotations

import logging
import sys
from pathlib import Path
from typing import Any, Dict, List

import numpy as np
import pytest

from gtopt_shared.water_values import DEFAULT_VOLL, WaterValueResolver

from ..junction_writer import JunctionWriter
from ..main import build_options, make_parser
from ..rules_policy import RulesPolicy
from .test_soft_storage_bounds import (
    MockCentralParser,
    MockManemParser,
    MockStageParser,
    _make_manem_entry,
    _make_reservoir_central,
)

_MIN = Path(__file__).parent.parent.parent / "cases" / "plp_min_1bus"

# 2 MW/(m3/s) at the reservoir + 1.5 at the serie plant below it.
_FACTOR = 3.5


def _centrals(*, vol_fin: float = 120.0, bus: int = 1) -> List[Dict[str, Any]]:
    rsv = _make_reservoir_central(vol_fin=vol_fin)
    rsv.update({"bus": bus, "efficiency": 2.0, "ser_hid": 11})
    serie = _make_reservoir_central("SerieB")
    serie.update(
        {"number": 11, "type": "serie", "bus": bus, "efficiency": 1.5, "vol_fin": 0}
    )
    fallas = [
        {"name": "F1a", "number": 90, "type": "falla", "bus": 1, "gcost": 400.0},
        {"name": "F1b", "number": 91, "type": "falla", "bus": 1, "gcost": 900.0},
        {"name": "F2a", "number": 92, "type": "falla", "bus": 2, "gcost": 600.0},
    ]
    return [rsv, serie, *fallas]


def _reservoir(options: Dict[str, Any], **kw: Any) -> Dict[str, Any]:
    writer = JunctionWriter(
        central_parser=MockCentralParser(_centrals(**kw)),
        manem_parser=MockManemParser(_make_manem_entry("RsvA", num_stages=4)),
        stage_parser=MockStageParser(num=4),
        options=options,
    )
    [system] = writer.to_json_array()
    return next(r for r in system["reservoir_array"] if r["name"] == "RsvA")


def _voll_cost() -> float:
    # VOLL = mean over buses of the cheapest falla rung: (400 + 600) / 2.
    return round(500.0 * _FACTOR * 1e6 / 3600.0, 2)


def test_soft_efin_prices_efin_at_voll_times_energy_factor():
    res = _reservoir({"rules_mode": "hard_first", "soft_efin": "on"})
    assert res["efin"] == pytest.approx(120.0)
    assert res["efin_cost"] == pytest.approx(_voll_cost())


def test_soft_efin_is_the_hard_first_default():
    assert _reservoir({})["efin_cost"] == pytest.approx(_voll_cost())


def test_soft_efin_leaves_the_maintenance_emin_hard():
    res = _reservoir({"rules_mode": "hard_first", "soft_efin": "on"})
    assert "soft_emin" not in res
    assert "soft_emin_cost" not in res


@pytest.mark.parametrize(
    "options",
    [
        {"rules_mode": "hard_first", "soft_efin": "off"},
        {"rules_mode": "legacy", "soft_efin": "on"},
    ],
)
def test_soft_efin_off_or_legacy_keeps_efin_hard(options):
    res = _reservoir(options)
    assert res["efin"] == pytest.approx(120.0)
    assert "efin_cost" not in res


def test_soft_efin_without_an_energy_factor_keeps_efin_hard(caplog):
    caplog.set_level(logging.INFO, logger="plp2gtopt.junction_writer")
    res = _reservoir({"rules_mode": "hard_first"}, bus=0)
    assert "efin_cost" not in res
    assert "no energy factor" in caplog.text


def test_soft_efin_skips_a_trivial_efin():
    res = _reservoir({"rules_mode": "hard_first"}, vol_fin=0.0)
    assert "efin_cost" not in res


def test_soft_efin_keeps_an_efin_at_the_vmin_floor_hard(caplog):
    # efin == vmin (50 hm3): efin is the vmin floor itself, a rule (the
    # column bound holds it under strict; under a user-selected lax mode
    # the efin row is the only terminal floor), so it stays hard.
    caplog.set_level(logging.INFO, logger="plp2gtopt.junction_writer")
    res = _reservoir({"rules_mode": "hard_first"}, vol_fin=50.0)
    assert res["efin"] == pytest.approx(50.0)
    assert "efin_cost" not in res
    assert "is the hard volume floor" in caplog.text


def test_soft_efin_keeps_an_efin_below_the_last_stage_manem_emin_hard():
    entry = _make_manem_entry("RsvA", num_stages=4)
    entry["stage"] = np.array([1, 4], dtype=np.int32)  # emin 80 at stage 4
    writer = JunctionWriter(
        central_parser=MockCentralParser(_centrals(vol_fin=70.0)),
        manem_parser=MockManemParser(entry),
        stage_parser=MockStageParser(num=4),
        options={"rules_mode": "hard_first"},
    )
    [system] = writer.to_json_array()
    res = next(r for r in system["reservoir_array"] if r["name"] == "RsvA")
    assert "efin_cost" not in res
    # the floor is the plpmanem emin of the last stage, not vmin 50
    assert writer._terminal_volume_floor(  # pylint: disable=protected-access
        _centrals()[0]
    ) == pytest.approx(80.0)


def test_soft_storage_bounds_cost_wins():
    # --soft-storage-bounds sets its own efin_cost (fallback 1000 x 1000
    # USD/hm3, capped): --soft-efin does not overwrite it.
    res = _reservoir({"rules_mode": "hard_first", "soft_storage_bounds": True})
    assert res["efin_cost"] != pytest.approx(_voll_cost())


def test_soft_efin_reuses_the_writer_resolver():
    resolver = WaterValueResolver(
        central_parser=MockCentralParser(_centrals()),
        options={"water_fail_cost": 50.0},
    )
    writer = JunctionWriter(
        central_parser=MockCentralParser(_centrals()),
        stage_parser=MockStageParser(num=4),
        options={"rules_mode": "hard_first"},
        water_value_resolver=resolver,
    )
    [system] = writer.to_json_array()
    res = next(r for r in system["reservoir_array"] if r["name"] == "RsvA")
    # VOLL, not the water-fail anchor (50 USD/MWh).
    assert res["efin_cost"] == pytest.approx(_voll_cost())


def test_resolver_voll_fallback_and_lookups():
    empty = WaterValueResolver(central_parser=MockCentralParser([]))
    assert empty.voll == pytest.approx(DEFAULT_VOLL)
    assert empty.energy_factor("nope") == pytest.approx(0.0)
    assert empty.central_number("nope") is None
    assert empty.cut_water_value("RsvA") is None

    wvr = WaterValueResolver(
        central_parser=MockCentralParser(_centrals()),
        cut_water_values={"RsvA": 80.0},
    )
    assert wvr.voll == pytest.approx(500.0)
    assert wvr.central_number("RsvA") == 10
    assert wvr.energy_factor("RsvA") == pytest.approx(_FACTOR)
    assert wvr.voll_flow_cost("RsvA") == pytest.approx(500.0 * _FACTOR)
    assert wvr.voll_volume_cost("RsvA") == pytest.approx(_voll_cost())
    assert wvr.cut_water_value("RsvA") == pytest.approx(80.0)


def test_resolver_skips_bad_falla_rows():
    bad = [
        {"name": "Fx", "number": 1, "type": "falla", "bus": "x", "gcost": 10.0},
        {"name": "Fy", "number": 2, "type": "falla", "bus": 3, "gcost": 0.0},
        {"name": "Fz", "type": "embalse"},
    ]
    wvr = WaterValueResolver(central_parser=MockCentralParser(bad))
    assert wvr.voll == pytest.approx(DEFAULT_VOLL)
    assert wvr.central_number("Fz") is None


def test_rules_policy_reports_a_soft_efin(tmp_path: Path):
    planning = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "R",
                    "junction": 1,
                    "emin": 0.0,
                    "emax": 100.0,
                    "eini": 50.0,
                    "efin": 90.0,
                    "efin_cost": 1234.5,
                }
            ],
            "junction_array": [{"uid": 1, "name": "J"}],
        },
    }
    report = RulesPolicy(planning, {"output_dir": tmp_path}).run()
    entry = next(r for r in report if r["kind"] == "efin")
    assert entry["action"] == "soft"
    assert "1234.5" in entry["note"]
    assert planning["system"]["reservoir_array"][0]["efin"] == pytest.approx(90.0)


def test_cli_defaults(monkeypatch: pytest.MonkeyPatch):
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", str(_MIN)])
    opts = build_options(make_parser().parse_args([str(_MIN)]))
    assert opts["soft_efin"] == "on"
    assert opts["invernada_embalsar"] == "priced"
    argv = [str(_MIN), "--soft-efin", "off", "--invernada-embalsar", "hard"]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    opts = build_options(make_parser().parse_args(argv))
    assert opts["soft_efin"] == "off"
    assert opts["invernada_embalsar"] == "hard"
