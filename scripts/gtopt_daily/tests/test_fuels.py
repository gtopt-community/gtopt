# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Gas / LNG tanks and fuel costs of the PCP week under ``--base pcp``."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow.parquet as pq
import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.fuels import (
    add_gas_tanks,
    find_gas_tanks,
    later_fuel_costs,
    stage_offtake,
    tank_elements,
)
from gtopt_daily.pcp_base import hourly, project_status_row
from gtopt_daily.pcp_overlay import OverlayOptions
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 2, 10)
N = 168


def _tank_system() -> dict[str, Any]:
    emax = [50.0] * N
    emax[71] = 0.0
    inflow = [0.0] * N
    inflow[72] = 24.0
    return {
        "generator_array": [
            {"uid": 1, "name": "CC", "fuel": "gas", "heat_rate": 0.2, "gcost": 3.0},
            {"uid": 2, "name": "HY"},
        ],
        "junction_array": [{"uid": 1, "name": "J"}, {"uid": 2, "name": "gastank_gas"}],
        "reservoir_array": [
            {"uid": 1, "name": "LAKE", "junction": "J", "eini": 5.0},
            {
                "uid": 2,
                "name": "gastank_gas",
                "junction": "gastank_gas",
                "eini": 10.0,
                "emax": [emax],
            },
            {"uid": 3, "name": "NO_TURBINE", "junction": "J"},
        ],
        "turbine_array": [
            {"uid": 1, "name": "t1", "generator": "HY", "main_reservoir": "LAKE"},
            {
                "uid": 2,
                "name": "t2",
                "generator": "CC",
                "main_reservoir": "gastank_gas",
                "junction_a": "gastank_gas",
            },
        ],
        "flow_array": [
            {"uid": 1, "name": "q", "junction": "J", "discharge": 1.0},
            {
                "uid": 2,
                "name": "cargo",
                "junction": "gastank_gas",
                "discharge": [[inflow]],
            },
        ],
    }


def test_find_gas_tanks_by_structure() -> None:
    assert find_gas_tanks(_tank_system()) == ["gastank_gas"]
    mixed = _tank_system()
    mixed["turbine_array"][0]["main_reservoir"] = "gastank_gas"
    assert not find_gas_tanks(mixed)


def test_add_gas_tanks_week_only() -> None:
    sysp = _tank_system()
    elems = tank_elements(sysp, ["gastank_gas"])
    assert {k: len(v) for k, v in elems.items()} == {
        "junction_array": 1,
        "reservoir_array": 1,
        "turbine_array": 1,
        "flow_array": 1,
    }
    base: dict[str, Any] = {"reservoir_array": [{"uid": 9, "name": "LAKE"}]}
    blocks = [24] * 7 + [3, 3]
    n = add_gas_tanks(base, elems, blocks, 7, 2)
    assert n["reservoir_array"] == 1
    tank = base["reservoir_array"][1]
    assert tank["uid"] == 10
    assert "active" not in tank  # its units run in every stage
    assert tank["emax"][8] == [50.0] * 3
    free = base["flow_array"][1]
    assert free["name"] == "gastank_gas_after_week" and free["fcost"] == 0.0
    assert free["active"] == [0] * 7 + [1, 1]
    assert base["flow_array"][0]["active"] == [1] * 7 + [0, 0]
    assert [len(r) for r in tank["emax"]] == blocks
    # emptied at hour 72 = last block of the third day
    assert tank["emax"][2][23] == 0.0 and tank["emax"][2][22] == 50.0
    cargo = base["flow_array"][0]["discharge"]
    assert len(cargo) == 2 and cargo[0] == cargo[1]
    assert cargo[1][3][0] == 24.0 and sum(map(sum, cargo[1])) == 24.0
    # the PCP system is not touched
    assert len(sysp["reservoir_array"][1]["emax"]) == 1
    with pytest.raises(ValueError, match="already in"):
        add_gas_tanks(base, tank_elements(sysp, ["gastank_gas"]), blocks, 7, 2)


def test_add_gas_tanks_rejects_other_length() -> None:
    sysp = _tank_system()
    sysp["reservoir_array"][1]["emax"] = [[1.0] * 24]
    with pytest.raises(ValueError, match="24 values, 168 hours"):
        add_gas_tanks({}, tank_elements(sysp, ["gastank_gas"]), [24] * 7, 7, 1)


def test_later_fuel_costs_no_double_count() -> None:
    sysp: dict[str, Any] = {
        "fuel_array": [
            {"uid": 1, "name": "gas", "price": 100.0},
            {"uid": 2, "name": "sunk", "price": 0.0},
            {"uid": 3, "name": "none"},
        ],
        "generator_array": [
            {"name": "MAPPED", "fuel": "gas", "heat_rate": 0.2, "gcost": 3.0},
            {"name": "OWN", "fuel": "gas", "heat_rate": 0.2, "gcost": 3.0},
            {"name": "BY_UID", "fuel": 1, "heat_rate": 0.1},
            {"name": "SUNK", "fuel": "sunk", "heat_rate": 0.2, "gcost": 3.0},
            {"name": "WIND"},
        ],
    }
    later = {("Generator", "MAPPED", "gcost"): np.full(4, 24.0)}
    assert later_fuel_costs(sysp, later, 4, N, hourly) == ["OWN", "BY_UID"]
    assert later[("Fuel", "gas", "price")].tolist() == [0.0] * 4
    assert ("Fuel", "sunk", "price") not in later
    assert later[("Generator", "MAPPED", "gcost")].tolist() == [24.0] * 4
    assert later[("Generator", "OWN", "gcost")] == pytest.approx([23.0] * 4)
    assert later[("Generator", "BY_UID", "gcost")] == pytest.approx([10.0] * 4)
    assert ("Generator", "SUNK", "gcost") not in later


def test_stage_offtake_keeps_the_weekly_budget() -> None:
    sysp: dict[str, Any] = {
        "fuel_array": [
            {"uid": 1, "name": "gas", "max_offtake": 700.0, "min_offtake": [[70.0]]},
            {"uid": 2, "name": "off", "max_offtake": 0.0},
            {"uid": 3, "name": "free"},
        ],
        "generator_array": [
            {"name": "A", "fuel": "gas", "heat_rate": 0.5, "pmax": 100.0},
            {"name": "B", "fuel": "off", "heat_rate": 0.5, "pmax": 0.0},
            {"name": "W"},
        ],
    }
    later = {("Generator", "B", "pmax"): np.array([np.nan, 40.0])}
    hours = [24.0] * 7 + [720.0]
    assert stage_offtake(sysp, later, hours, 7, hourly) == ["gas", "off"]
    fuels: dict[str, Any] = {f["name"]: f for f in sysp["fuel_array"]}
    gas, off, free = fuels["gas"], fuels["off"], fuels["free"]
    assert gas["max_offtake"][:7] == pytest.approx([100.0] * 7)
    assert gas["max_offtake"][7] > 0.5 * 100.0 * 720.0
    assert gas["min_offtake"] == pytest.approx([10.0] * 7 + [0.0])
    # a band closed in the week stays closed there, not in the PLP months
    assert off["max_offtake"][:7] == [0.0] * 7
    assert off["max_offtake"][7] > 0.5 * 40.0 * 720.0
    assert "max_offtake" not in free


def test_stage_offtake_daily_cap_ends_with_the_week() -> None:
    """The later blocks get a daily rate that cannot bind."""
    sysp: dict[str, Any] = {
        "fuel_array": [
            {"uid": 1, "name": "gas", "max_offtake_day": 300.0},
            {"uid": 2, "name": "free"},
        ],
        "generator_array": [
            {"name": "A", "fuel": "gas", "heat_rate": 0.5, "pmax": 100.0},
        ],
    }
    later: dict[tuple[str, str, str], np.ndarray] = {}
    assert stage_offtake(sysp, later, [168.0, 720.0], 1, hourly, 4) == ["gas"]
    cap = later[("Fuel", "gas", "max_offtake_day")]
    assert cap.shape == (4,)
    assert (cap > 24.0 * 0.5 * 100.0).all()
    # the cap of the week itself is not touched
    assert sysp["fuel_array"][0] == {
        "uid": 1,
        "name": "gas",
        "max_offtake_day": 300.0,
    }
    assert ("Fuel", "free", "max_offtake_day") not in later


def test_stage_offtake_group_cap_ends_with_the_week() -> None:
    """A fuel group: weighted burn of its fuels, given by name or by uid."""
    sysp: dict[str, Any] = {
        "fuel_array": [{"uid": 1, "name": "d1"}, {"uid": 2, "name": "d2"}],
        "fuel_group_array": [
            {
                "uid": 1,
                "name": "diesel",
                "fuels": ["d1", 2],
                "coefficients": [1.0, 3.0],
                "max_offtake_day": 500.0,
            },
            {"uid": 2, "name": "no_cap", "fuels": ["d1"]},
        ],
        "generator_array": [
            {"name": "A", "fuel": "d1", "heat_rate": 0.5, "pmax": 100.0},
            {"name": "B", "fuel": "d2", "heat_rate": 0.2, "pmax": 100.0},
        ],
    }
    later: dict[tuple[str, str, str], np.ndarray] = {}
    assert stage_offtake(sysp, later, [168.0, 720.0], 1, hourly, 4) == ["diesel"]
    cap = later[("FuelGroup", "diesel", "max_offtake_day")]
    assert cap == pytest.approx(np.full(4, 24.0 * 1.01 * 110.0 + 1.0))
    assert list(later) == [("FuelGroup", "diesel", "max_offtake_day")]
    assert sysp["fuel_group_array"][0]["max_offtake_day"] == 500.0


def _build(
    tmp_path: Path, tank_unit: str = "G_TH", inertia_term: str = "exogenous", **kw: Any
) -> tuple[dict, dict, Path]:
    write_base(tmp_path / "base")
    path = write_pcp(tmp_path / "pcp", DAY)
    case = json.loads(path.read_text(encoding="utf-8"))
    sysp = case["system"]
    tank = _tank_system()
    gth = sysp["generator_array"][0]
    gth["gcost"] = 5.0
    sysp["fuel_array"][0].update(price=0.0)
    sysp["fuel_array"][1].update(price=10.0, max_offtake=70.0)
    sysp["generator_array"][4].update(heat_rate=0.5, gcost=1.0)
    for arr in ("junction_array", "reservoir_array", "turbine_array", "flow_array"):
        for e in tank[arr]:
            if "gastank_gas" in (e["name"], e.get("junction"), e.get("junction_a")):
                e["uid"] = 50
                if arr == "turbine_array":
                    e["generator"] = tank_unit
                sysp.setdefault(arr, []).append(e)
    sysp["reserve_provision_array"] = [
        {"uid": 1, "name": "cold", "generator": "G_TH", "offline": True}
    ]
    sysp["inertia_zone_array"] = [{"uid": 1, "name": "H"}]
    sysp["reserve_zone_array"] = [
        {"uid": 1, "name": "CPF", "inertia_zone": "H", "inertia_term": inertia_term}
    ]
    case["options"]["model_options"]["contingency_mode"] = "preventive"
    sysp["decision_variable_array"] = [{"uid": 1, "name": "alpha", "cost": 1.0}]
    (tmp_path / "pcp" / "uc_terminal_value.pampl").write_text(
        'constraint a_cut:\n  decision_variable("alpha").value + 24 * '
        'reservoir("gastank_gas").efin >= 240, for(block in {168});\n',
        encoding="utf-8",
    )
    (tmp_path / "pcp" / "uc_commitment.pampl").write_text(
        'constraint needs_uc:\n  commitment("uc_G_TH").status >= 0;\n'
        'constraint mutex:\n  1 * commitment("uc_G_TH").status + '
        '1 * commitment("uc_PCP_ONLY_GEN").status <= 1;\n',
        encoding="utf-8",
    )
    sysp["user_constraint_files"] = ["uc_terminal_value.pampl", "uc_commitment.pampl"]
    path.write_text(json.dumps(case), encoding="utf-8")
    out = tmp_path / "out"
    rep = build_case(
        tmp_path / "base", out, DAY, tmp_path / "pcp", BuildOptions(base="pcp", **kw)
    )
    name = rep["case_json"]
    return rep, json.loads((out / name).read_text(encoding="utf-8")), out


@pytest.mark.parametrize(("phase0_stages", "n0"), [("week", 1), ("day", 7)])
def test_build_pcp_base_keeps_gas_tanks(
    tmp_path: Path, phase0_stages: str, n0: int
) -> None:
    rep, case, out = _build(tmp_path, layout=LayoutOptions(phase0_stages=phase0_stages))
    sys_ = case["system"]
    n_stages = len(case["simulation"]["stage_array"])
    assert rep["pcp_base"]["gas_tanks"] == ["gastank_gas"]
    tank = next(r for r in sys_["reservoir_array"] if r["name"] == "gastank_gas")
    assert tank["eini"] == 10.0  # its own volume frame, not a PLP reservoir's
    assert any(t["generator"] == "G_TH" for t in sys_["turbine_array"])
    cargo = next(f for f in sys_["flow_array"] if f["name"] == "cargo")
    assert len(cargo["discharge"]) == len(case["simulation"]["scenario_array"])
    # the future value of the tank survives, the constraint stays active
    text = (out / "uc_terminal_value.pampl").read_text(encoding="utf-8")
    assert "inactive" not in text and 'reservoir("gastank_gas").efin' in text
    # fuel x: priced in the week, all-in cost afterwards
    price = pq.read_table(out / "Fuel" / "price.parquet").to_pandas()
    x = price[
        price["uid"] == next(f["uid"] for f in sys_["fuel_array"] if f["name"] == "x")
    ]
    assert set(x[x["stage"] <= n0]["value"]) == {10.0}
    assert set(x[x["stage"] > n0]["value"]) == {0.0}
    fuel_x = next(f for f in sys_["fuel_array"] if f["name"] == "x")
    # the weekly PCP budget: one row on the week stage, or split by day
    assert sum(fuel_x["max_offtake"][:n0]) == pytest.approx(70.0)
    assert fuel_x["max_offtake"][0] == pytest.approx(70.0 / n0)
    assert len(fuel_x["max_offtake"]) == n_stages
    assert sys_["commitment_array"]
    assert sys_["reserve_provision_array"][0]["offline"] is True


def test_build_pcp_base_without_commitments(tmp_path: Path) -> None:
    rep, case, out = _build(tmp_path, overlay=OverlayOptions(commitments=False))
    assert not case["system"].get("commitment_array")
    assert rep["pcp_base"]["counts"]["commitments_dropped"] == 3
    assert rep["pcp_base"]["inertia_zones_dropped"] == ["H"]
    assert "inertia_zone_array" not in case["system"]
    assert "offline" not in case["system"]["reserve_provision_array"][0]
    assert case["options"]["model_options"]["contingency_mode"] == "off"
    assert rep["contingency_mode_week"] == "preventive"
    text = (out / "uc_commitment.pampl").read_text(encoding="utf-8")
    assert text.startswith("inactive constraint needs_uc")
    assert rep["pcp_base"]["status_rows_projected_on_dispatch"] == ["mutex"]
    assert '0.1 * generator("PCP_ONLY_GEN").generation <= 1' in text


def test_build_pcp_base_tank_unit_needs_a_later_cost(tmp_path: Path) -> None:
    # PCP_ONLY_GEN has no PLP counterpart: its gas would be free after the week
    with pytest.raises(ValueError, match="without a PLP cost.*PCP_ONLY_GEN"):
        _build(tmp_path, tank_unit="PCP_ONLY_GEN")


def test_project_status_row() -> None:
    peak = {"u1": ("CC_A", 100.0), "u2": ("CC_B", 250.0), "u0": ("OFF", 0.0)}
    body = (
        '\n 1 * commitment("u1").status + 2 * commitment("u2").status '
        "+ commitment('u0').status <= 1"
    )
    out = project_status_row(body, peak)
    assert out is not None
    assert " ".join(out.split()) == (
        '0.01 * generator("CC_A").generation + '
        '0.008 * generator("CC_B").generation <= 1'
    )
    # not a pure status row, another sense, an unknown or a dead unit
    assert project_status_row('generator("a").generation <= 1', peak) is None
    assert project_status_row('commitment("u1").status >= 1', peak) is None
    assert project_status_row('commitment("zz").status <= 1', peak) is None
    assert project_status_row('commitment("u0").status <= 1', peak) is None
    assert (
        project_status_row(
            '1 * commitment("u1").status - 1 * commitment("u2").status <= 0', peak
        )
        is None
    )


def test_no_commitments_needs_exogenous_inertia(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="--reserve-inertia-term exogenous"):
        _build(
            tmp_path,
            inertia_term="commitment",
            overlay=OverlayOptions(commitments=False),
        )
