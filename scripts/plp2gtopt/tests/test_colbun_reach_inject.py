"""plp2gtopt → gtopt_expand plumbing of the Colbún 422.3 m reachability.

``_inject_colbun_reach`` hands gtopt_expand the per-scenario basin
inflows, Colbún's per-stage ``emax`` and the upstream storage; the
Maule expansion then relaxes ``maule_ahorro_cota_colbun_1oct`` only in
the (scenario, end-of-September) pairs no decision can reach.
Synthetic parsers only.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from gtopt_expand.colbun_reach import DEFAULT_BASIN_INFLOWS
from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.tests import test_maule_savings as msav
from plp2gtopt.gtopt_writer import GTOptWriter

# 12 monthly stages Apr..Mar, one block each (msav fixture calendar)
_MONTHS = [4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3]
_HOURS = [msav._HOURS[m] for m in _MONTHS]  # pylint: disable=protected-access
_WET = 100.0 / len(DEFAULT_BASIN_INFLOWS)  # basin total 100 m3/s
_DRY = 1.0 / len(DEFAULT_BASIN_INFLOWS)  # basin total 1 m3/s


class _Aflce:
    """Two hydrologies: column 0 wet, column 1 dry, for every name."""

    def __init__(self, names: set[str]) -> None:
        self.names = names

    def get_flow_by_name(self, name: str) -> dict[str, Any] | None:
        if name not in self.names:
            return None
        return {
            "name": name,
            "num_hydrologies": 2,
            "block": list(range(1, 13)),
            "flow": [[_WET, _DRY] for _ in range(12)],
        }


class _Manem:
    def get_manem_by_name(self, name: str) -> dict[str, Any] | None:
        if name != "COLBUN":
            return None
        return {"name": name, "stage": [2, 3, 99], "emax": [1400.0, 1450.0, 1.0]}


def _writer(names: set[str] | None = None, manem: bool = True) -> GTOptWriter:
    parsed: dict[str, Any] = {
        "aflce_parser": _Aflce(set(DEFAULT_BASIN_INFLOWS) if names is None else names),
        "block_parser": SimpleNamespace(
            blocks=[
                {"stage": k + 1, "number": k + 1, "duration": h}
                for k, h in enumerate(_HOURS)
            ]
        ),
    }
    if manem:
        parsed["manem_parser"] = _Manem()
    w = GTOptWriter(SimpleNamespace(parsed_data=parsed))  # type: ignore[arg-type]
    w.planning["simulation"] = {
        "scenario_array": [
            {"uid": 1, "hydrology": 0},
            {"uid": 2, "hydrology": 1},
            {"uid": 9, "input_directory": "other"},  # not a forward scenario
        ]
    }
    w.planning["system"]["reservoir_array"] = [
        {"name": "COLBUN", "emax": 1500.0, "eini": 600.0, "junction": "COLBUN"},
        {"name": "LMAULE", "emax": 1000.0, "emin": 900.0, "eini": 950.0},
        {"name": "CIPRESES", "capacity": 20.0, "emin": "emin_sched", "eini": 5.0},
    ]
    return w


def _cfg(**level: Any) -> dict[str, Any]:
    lvl = {"enabled": True, "volume_422_3": 950.0}
    lvl.update(level)
    return {
        "central_colbun": "COLBUN",
        "central_maule": "LMAULE",
        "central_invernada": "CIPRESES",
        "central_melado": "PEHUENCHE",  # not a reservoir here: stores nothing
        "colbun_vmax": 1500.0,
        "agreements": {"savings_2025": {"enabled": True, "colbun_level": lvl}},
    }


def test_inject_table():
    cfg = _cfg()
    _writer()._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    reach = cfg["colbun_reach"]
    assert reach["basin_inflows"] == list(DEFAULT_BASIN_INFLOWS)
    assert reach["scenarios"] == [1, 2]
    assert reach["hydrologies"] == [0, 1]
    assert reach["inflow"][0] == pytest.approx([100.0] * 12)
    assert reach["inflow"][1] == pytest.approx([1.0] * 12)
    # plpmanem overrides the scalar emax (stage 99 is beyond the horizon)
    assert reach["emax"] == pytest.approx([1500.0, 1400.0, 1450.0] + [1500.0] * 9)
    assert reach["upstream_reservoirs"] == ["LMAULE", "CIPRESES"]
    # LMAULE 1000-900 + CIPRESES 20-0 (non-scalar emin counts 0)
    assert reach["upstream_capacity"] == pytest.approx(120.0)
    assert reach["upstream_initial"] == pytest.approx(50.0 + 5.0)
    json.dumps(reach)


def test_the_hydrology_follows_plpidsim():
    """PLP takes the next column in January; the means do the same."""
    w = _writer()
    w.options = {"_hydrology_stage_maps": {1: {st: int(st > 9) for st in range(1, 13)}}}
    cfg = _cfg()
    w._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    inflow = cfg["colbun_reach"]["inflow"]
    assert inflow[0] == pytest.approx([100.0] * 9 + [1.0] * 3)
    assert inflow[1] == pytest.approx([1.0] * 12)
    every = w._hoya_inter_stage_means(  # pylint: disable=protected-access
        list(DEFAULT_BASIN_INFLOWS), every_hydrology=True
    )
    assert isinstance(every, dict)
    assert [row[0] for row in every["by_scenario"]] == pytest.approx([100.0, 1.0])


def test_inject_single_scenario_and_no_manem():
    w = _writer(manem=False)
    w.planning["simulation"] = {}
    cfg = _cfg(upstream_reservoirs=[], basin_inflows=["COLBUN"])
    w._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    reach = cfg["colbun_reach"]
    assert reach["scenarios"] == [1]
    assert reach["hydrologies"] == [0]
    assert reach["inflow"] == [pytest.approx([_WET] * 12)]
    assert reach["emax"] == pytest.approx([1500.0] * 12)
    assert reach["upstream_capacity"] == 0.0


@pytest.mark.parametrize(
    "cfg",
    [
        {},
        {"agreements": {"savings_2025": {"enabled": False}}},
        {"agreements": {"savings_2025": {"enabled": True}}},
        _cfg(enabled=False),
        _cfg(reachability="off"),
    ],
)
def test_inject_off(cfg):
    _writer()._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    assert "colbun_reach" not in cfg


def test_missing_inflow_never_relaxes(caplog):
    cfg = _cfg()
    with caplog.at_level(logging.WARNING):
        _writer(names={"COLBUN"})._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    assert "colbun_reach" not in cfg
    assert "not in plpaflce.dat" in caplog.text
    w = _writer()
    w.parser.parsed_data["block_parser"] = SimpleNamespace(blocks=[])
    w._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    assert "colbun_reach" not in cfg


def test_unknown_upstream_volume_never_relaxes(caplog):
    w = _writer()
    w.planning["system"]["reservoir_array"][1]["eini"] = "eini_sched"
    cfg = _cfg()
    with caplog.at_level(logging.WARNING):
        w._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    assert "colbun_reach" not in cfg
    assert "LMAULE" in caplog.text


def test_inject_from_the_agreements_file(tmp_path):
    path = tmp_path / "agreements.json"
    path.write_text(json.dumps(_cfg()["agreements"]), encoding="utf-8")
    w = _writer()
    w._water_rights_options = {"maule_agreements": str(path)}  # pylint: disable=protected-access
    cfg = {k: v for k, v in _cfg().items() if k not in ("agreements", "colbun_vmax")}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    assert cfg["colbun_eini"] == pytest.approx(600.0)
    assert cfg["colbun_vmax"] == pytest.approx(1500.0)
    assert cfg["colbun_reach"]["scenarios"] == [1, 2]


def test_plumbing_relaxes_only_the_dry_scenario(tmp_path: Path):
    cfg = _cfg(upstream_reservoirs=[])
    _writer()._inject_colbun_reach(cfg)  # pylint: disable=protected-access
    agr = MauleAgreement(
        msav._maule_cfg(  # pylint: disable=protected-access
            msav._agreements(),  # pylint: disable=protected-access
            rules_mode="hard_first",
            colbun_eini=600.0,
            colbun_reach=cfg["colbun_reach"],
        ),
        stage_parser=msav._stages(),  # pylint: disable=protected-access
    )
    out = agr.to_json_dict(output_dir=tmp_path)
    pampl = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
    assert "for(scenario in {1}, stage in {6});" in pampl
    assert "for(scenario in {2}, stage in {6});" in pampl
    relaxed = [r for r in agr.rules_report if r["action"] == "relaxed"]
    assert [(r["scenario"], r["hydrology"], r["stage"]) for r in relaxed] == [(2, 1, 6)]
    assert relaxed[0]["rhs"] < 950.0
