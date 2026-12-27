# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--plexos-hydro-ucs``: hydro rules of PLEXOS as rules on the water."""

from __future__ import annotations

import copy
import csv
import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.built_gtopt import resolve_built_gtopt
from plexos2gtopt import main as plexos_main
from plexos2gtopt._uc_hydro_native import RULES, apply_hydro_rules

_PF = 0.72


def _gen(plant: str, unit: int) -> str:
    return f'1 * generator("{plant}_U{unit}").generation'


def _case(row: dict[str, Any], plant: str = "PANGUE", **lake: Any) -> dict[str, Any]:
    """A lake with two units; the second is in maintenance (no turbine)."""
    return {
        "generator_array": [
            {"uid": 1, "name": f"{plant}_U1", "bus": "b1", "pmax": 300.0},
            {"uid": 2, "name": f"{plant}_U2", "bus": "b1", "pmax": 0.0},
        ],
        "junction_array": [
            {"uid": 1, "name": plant},
            {"uid": 2, "name": "sea", "drain": True},
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": plant,
                "junction": plant,
                "eini": 10.0,
                "emin": 0.0,
                "emax": 100.0,
                "spillway_cost": 0.1,
                "spillway_capacity": 500.0,
                **lake,
            }
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": f"turbine_{plant}_U1",
                "generator": f"{plant}_U1",
                "main_reservoir": plant,
                "junction_a": plant,
                "junction_b": "sea",
                "production_factor": _PF,
            }
        ],
        "waterway_array": [
            {
                "uid": 9,
                "name": "eco",
                "junction_a": plant,
                "junction_b": "sea",
                "fmin": 27.1,
                "fmax": 27.1,
            }
        ],
        "flow_array": [
            {"uid": 1, "name": "in", "junction": plant, "discharge": [[[73.0] * 48]]}
        ],
        "user_constraint_array": [{"uid": 1, **row}],
    }


def _pangue(**extra: Any) -> dict[str, Any]:
    return {
        "name": "PANGUEcaudal_min_diario",
        "expression": f"{_gen('PANGUE', 1)} + {_gen('PANGUE', 2)} >= 691.2",
        "constraint_type": "energy",
        "daily_sum": True,
        **extra,
    }


def _ralco(limit: float, **extra: Any) -> dict[str, Any]:
    return {
        "name": "RALCOramp_max_e1",
        "expression": f"{_gen('RALCO', 1)} + {_gen('RALCO', 2)} <= {limit}",
        "constraint_type": "energy",
        "daily_sum": True,
        **extra,
    }


def _only(system: dict[str, Any]) -> dict[str, Any]:
    (row,) = system["user_constraint_array"]
    return row


def test_daily_energy_becomes_the_daily_flow_of_the_order() -> None:
    system = _case(_pangue())
    report = apply_hydro_rules(system)
    assert report["replaced"] == {
        "PANGUEcaudal_min_diario": {"rule": "PANGUE_caudal_min_diario", "m3s": 40.0}
    }
    row = _only(system)
    assert row["name"] == "PANGUE_caudal_min_diario" and row["daily_sum"] is True
    # both units count, and the spill at one m3/s for each m3/s
    assert row["expression"] == (
        '1.38888888889 * generator("PANGUE_U1").generation'
        ' + 1.38888888889 * generator("PANGUE_U2").generation'
        ' + 1 * reservoir("PANGUE").spill >= 960'
    )
    assert "PANGUEcaudal_min_diario" in row["description"]


def test_hourly_row_counts_its_own_spill_once() -> None:
    system = _case(
        {
            "name": "ANGOSTURAeco",
            "expression": f"{_gen('ANGOSTURA', 1)}"
            ' + 0.72 * waterway("Vert_ANGOSTURA").flow >= 36',
        },
        "ANGOSTURA",
    )
    system["waterway_array"].append(
        {"name": "Vert_ANGOSTURA", "junction_a": "ANGOSTURA", "fmax": 100.0}
    )
    assert apply_hydro_rules(system)["replaced"]["ANGOSTURAeco"]["m3s"] == 50.0
    text = _only(system)["expression"]
    assert text.count("Vert_ANGOSTURA") == 1 and text.endswith(">= 50")


def test_ralco_budget_becomes_the_drawdown() -> None:
    # 24 h x 0.72 x (73 inflow + 62 drawdown - 27.1 of the ecological flow)
    system = _case(_ralco(24 * _PF * (73.0 + 62.0 - 27.1)), "RALCO")
    entry = apply_hydro_rules(system)["replaced"]["RALCOramp_max_e1"]
    assert entry["rule"] == "RALCO_descenso_diario"
    assert entry["m3s"] == pytest.approx(62.0)
    row = _only(system)
    lhs, rhs = row["expression"].split(" <= ")
    assert lhs == '1 * reservoir("RALCO").extraction + 1 * reservoir("RALCO").drain'
    assert float(rhs) == pytest.approx(24 * 62.0)
    assert "rhs" not in row


def test_limit_held_all_week_uses_the_inflow_of_its_first_day() -> None:
    budget = 24 * _PF * (73.0 + 62.0 - 27.1)
    system = _case(_ralco(budget, rhs=[[budget] * 48]), "RALCO")
    system["flow_array"][0]["discharge"] = [[[73.0] * 24 + [80.0] * 24]]
    entry = apply_hydro_rules(system)["replaced"]["RALCOramp_max_e1"]
    assert entry["m3s"] == entry["m3s_min"] == pytest.approx(62.0)


def test_limit_of_each_day_uses_the_inflow_of_that_day() -> None:
    days = [24 * _PF * (q + 62.0 - 27.1) for q in (73.0, 80.0)]
    system = _case(_ralco(days[0], rhs=[[d for d in days for _ in range(24)]]), "RALCO")
    system["flow_array"][0]["discharge"] = [[[73.0] * 24 + [80.0] * 24]]
    apply_hydro_rules(system)
    assert _only(system)["rhs"][0] == pytest.approx([24 * 62.0] * 48)


def test_reserve_terms_stay_as_water() -> None:
    row = _ralco(5000.0)
    row["name"] = "RALCOramp_max_e2"
    row["expression"] = (
        f'{_gen("RALCO", 1)} + 0.36 * reserve_provision("p").up'
        ' - 0.72 * reserve_provision("p").dn <= 5000'
    )
    system = _case(row, "RALCO", spillway_capacity=0.0)
    apply_hydro_rules(system)
    assert _only(system)["expression"].startswith(
        '1 * reservoir("RALCO").extraction + 0.5 * reserve_provision("p").up'
        ' - 1 * reserve_provision("p").dn <= '
    )


def _power_without_turbine(s: dict[str, Any]) -> None:
    s["generator_array"][1]["pmax"] = 100.0


def _two_factors(s: dict[str, Any]) -> None:
    extra = {"generator": "PANGUE_U2", "production_factor": 0.8}
    s["turbine_array"].append({**s["turbine_array"][0], **extra})


def _variable_factor(s: dict[str, Any]) -> None:
    s["turbine_array"][0]["production_factor"] = [[0.7, 0.8]]


def _penalty(s: dict[str, Any]) -> None:
    _only(s)["penalty"] = 10.0


def _hourly_limit(s: dict[str, Any]) -> None:
    _only(s)["rhs"] = [[691.0, 700.0]]


def _taken(s: dict[str, Any]) -> None:
    s["user_constraint_array"].insert(0, {"name": "PANGUE_caudal_min_diario"})


@pytest.mark.parametrize(
    ("change", "why"),
    [
        (_power_without_turbine, "has power and no turbine"),
        (_two_factors, "different production factors"),
        (_variable_factor, "not constant"),
        (_penalty, "penalty"),
        (_hourly_limit, "changes with time"),
        (_taken, "already has"),
    ],
)
def test_smallest_flow_that_is_not_exact_stays(change: Any, why: str) -> None:
    system = _case(_pangue())
    change(system)
    before = copy.deepcopy(system)
    report = apply_hydro_rules(system)
    assert system == before and not report["replaced"]
    assert why in report["kept"]["PANGUEcaudal_min_diario"]


def _free_arc(s: dict[str, Any]) -> None:
    s["waterway_array"][0]["fmax"] = 50.0


def _arc_in(s: dict[str, Any]) -> None:
    s["waterway_array"].append({"name": "up", "junction_a": "x", "junction_b": "RALCO"})


def _below_inflow(s: dict[str, Any]) -> None:
    s["flow_array"][0]["discharge"] = 5000.0


def _no_lake(s: dict[str, Any]) -> None:
    s["reservoir_array"] = []


@pytest.mark.parametrize(
    ("change", "why"),
    [
        (_free_arc, "eco is not fixed"),
        (_arc_in, "brings water"),
        (_below_inflow, "below the inflow"),
        (_no_lake, "no lake"),
    ],
)
def test_drawdown_that_is_not_exact_stays(change: Any, why: str) -> None:
    system = _case(_ralco(2000.0), "RALCO")
    change(system)
    before = copy.deepcopy(system)
    assert why in apply_hydro_rules(system)["kept"]["RALCOramp_max_e1"]
    assert system == before


def test_mode_plexos_inactive_rows_and_the_two_passes() -> None:
    system = _case(_pangue())
    before = copy.deepcopy(system)
    assert not apply_hydro_rules(system, "plexos")["replaced"] and system == before
    assert not apply_hydro_rules(system, daily=False)["replaced"] and system == before
    assert apply_hydro_rules(system, daily=True)["replaced"]
    off = _case(_pangue(active=False))
    assert not apply_hydro_rules(off)["replaced"]
    with pytest.raises(ValueError, match="plexos-hydro-ucs"):
        apply_hydro_rules(system, "other")


def test_every_rule_has_its_own_name() -> None:
    assert len({r.name for r in RULES.values()}) == len(RULES)


@pytest.mark.parametrize(
    ("flags", "mode"),
    [
        ([], "flow"),
        (["--plexos-hydro-ucs", "plexos"], "plexos"),
        (["--legacy-profile", "cen"], "plexos"),
        (["--legacy-profile", "cen", "--plexos-hydro-ucs", "flow"], "flow"),
    ],
)
def test_cli(
    flags: list[str], mode: str, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: dict[str, Any] = {}

    def fake(options: dict[str, Any]) -> int:
        seen.update(options)
        return 0

    monkeypatch.setattr(plexos_main, "convert_plexos_bundle", fake)
    (tmp_path / "bundle").mkdir()
    plexos_main.main([str(tmp_path / "bundle"), "-o", str(tmp_path / "out"), *flags])
    assert seen["plexos_hydro_ucs"] == mode


def _solve(row: dict[str, Any], mode: str, folder: Path, **lake: Any) -> float:
    """Energy [MWh] of the plant in one day; it costs more than the thermal."""
    gtopt = resolve_built_gtopt()
    if gtopt is None:
        pytest.skip("no compiled gtopt")
    system = _case(
        row, "PANGUE" if str(row["name"]).startswith("PANGUE") else "RALCO", **lake
    )
    system["waterway_array"] = []
    system["flow_array"][0]["discharge"] = 73.0
    system["generator_array"][0]["gcost"] = lake.get("gcost", 50.0)
    system["reservoir_array"][0].pop("gcost", None)
    system["generator_array"].append(
        {"uid": 3, "name": "th", "bus": "b1", "pmax": 500.0, "gcost": 20.0}
    )
    system["bus_array"] = [{"uid": 1, "name": "b1"}]
    system["demand_array"] = [{"uid": 1, "name": "d", "bus": "b1", "lmax": 300.0}]
    apply_hydro_rules(system, mode)
    case = {
        "options": {
            "output_directory": str(folder / "out"),
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000},
        },
        "simulation": {
            "block_array": [{"uid": k + 1, "duration": 1} for k in range(24)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 24, "chronological": True}
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": system,
    }
    folder.mkdir(parents=True)
    path = folder / "case.json"
    path.write_text(json.dumps(case), encoding="utf-8")
    subprocess.run([str(gtopt), str(path)], cwd=folder, check=True, capture_output=True)
    energy = 0.0
    for file in (folder / "out" / "Generator").glob("generation_sol*.csv"):
        with file.open(encoding="utf-8") as fh:
            energy += sum(
                float(r["value"]) for r in csv.DictReader(fh) if r["uid"] == "1"
            )
    return energy


@pytest.mark.integration
def test_spill_meets_the_river_flow_but_not_the_plexos_row(tmp_path: Path) -> None:
    """A full lake spills 73 m³/s: the river has its 40 m³/s with no power."""
    full = {"eini": 100.0, "efin": 100.0}
    plexos = _solve(_pangue(), "plexos", tmp_path / "a", **full)
    assert plexos == pytest.approx(691.2)
    assert _solve(_pangue(), "flow", tmp_path / "b", **full) == pytest.approx(0.0)


@pytest.mark.integration
def test_both_forms_of_ralco_agree_without_spill(tmp_path: Path) -> None:
    """Free water: the lake falls its daily maximum, in either form."""
    row = _ralco(24 * _PF * (73.0 + 62.0))
    lake = {"eini": 90.0, "gcost": 0.0}
    plexos = _solve(row, "plexos", tmp_path / "a", **lake)
    assert plexos == pytest.approx(24 * _PF * 135.0)
    assert _solve(row, "flow", tmp_path / "b", **lake) == pytest.approx(plexos)
