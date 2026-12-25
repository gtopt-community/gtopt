# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixes from the audit against the published Chilean run (32pz-5z38).

Each test pins one reading / construction fix of
``docs/scripts/ameba2gtopt.md`` (changelog): auxiliary consumption, ESS
derating, AMEBA's discounting, off-the-hour series entries, the
secondary reserve rule.
"""

from __future__ import annotations

import argparse
import shutil
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from ameba2gtopt.convert import ConvertOptions, ConvertResult, convert
from ameba2gtopt.reader import read_package
from ameba2gtopt.timegrid import ameba_capex_factor, build_time_grid, crf

from .conftest import PREFIX


def _copy(package_dir: Path, tmp_path: Path) -> Path:
    dst = tmp_path / "Input"
    shutil.copytree(package_dir, dst)
    return dst


def _set(root: Path, cls: str, column: str, values: dict[str, object]) -> None:
    """Set *column* of the *cls* table for the named rows (others 0)."""
    path = root / f"{PREFIX}_{cls}.csv"
    frame = pd.read_csv(path, keep_default_na=False)
    frame[column] = [values.get(n, 0) for n in frame["name"]]
    frame.to_csv(path, index=False)


def _run(root: Path, **kw: Any) -> ConvertResult:
    kw.setdefault("years", [2020])
    kw.setdefault("months", [1])
    kw.setdefault("hours_per_block", 24)
    return convert(read_package(root), ConvertOptions(name="tiny", **kw))


def _by_name(result: ConvertResult, array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in result.planning["system"].get(array, [])}


def test_auxiliary_consumption(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _set(root, "ThermalGenerator", "auxserv", {"Coal�1": 0.1})
    _set(root, "PvGenerator", "auxserv", {"PV_old": 0.05})
    _set(root, "HydroGenerator", "auxserv", {"Hydro_Dam": 0.2})
    base = _run(package_dir)
    res = _run(root)
    gens, gens0 = _by_name(res, "generator_array"), _by_name(base, "generator_array")
    # thermal: pmax (derated) and cost per net MWh
    assert gens["Coal1"]["pmax"] == pytest.approx(0.9 * gens0["Coal1"]["pmax"])
    # one stage, one block: the schedules are scalars
    assert gens["Coal1"]["gcost"] == pytest.approx(gens0["Coal1"]["gcost"] / 0.9)
    rate = gens["Coal1"]["emissions"][0]["rate"]
    assert rate == pytest.approx(gens0["Coal1"]["emissions"][0]["rate"] / 0.9)
    # PV: the profile carries the net factor
    prof = _by_name(res, "generator_profile_array")["PV_old_prof"]["profile"]
    prof0 = _by_name(base, "generator_profile_array")["PV_old_prof"]["profile"]
    assert prof == pytest.approx(0.95 * prof0)
    # hydro: net MW per m³/s
    turb = _by_name(res, "turbine_array")["Hydro_Dam"]
    turb0 = _by_name(base, "turbine_array")["Hydro_Dam"]
    assert turb["production_factor"] == pytest.approx(0.8 * turb0["production_factor"])
    tech = res.technology.set_index("name")["net"]
    assert tech["Coal1"] == pytest.approx(0.9)
    assert tech["Odd"] == pytest.approx(1.0)


def test_ess_power_derating(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _set(root, "ESS", "unavailability", {"ESS_4h": 0.1, "ESS_old": 0.2})
    res = _run(root, years=None, months=[1], hours_per_block=24)
    bats = _by_name(res, "battery_array")
    new = bats["ESS_4h"]
    # one power module = 1 MW built = 0.9 MW usable; energy stays 4 h x built
    assert new["power_expcap"] == pytest.approx(0.9)
    assert new["power_capmax"] == pytest.approx(90.0)
    assert new["energy_power_ratio"] * new["power_expcap"] == pytest.approx(4.0)
    base = _by_name(_run(package_dir, years=None), "battery_array")["ESS_4h"]
    assert new["power_annual_capcost"] * 0.9 == pytest.approx(
        base["power_annual_capcost"]
    )
    old = bats["ESS_old"]
    assert old["pmax_charge"] == pytest.approx(16.0)
    assert old["pmax_discharge"] == pytest.approx(16.0)
    assert old["emax"] == 40.0
    assert res.technology.set_index("name")["net"]["ESS_4h"] == pytest.approx(0.9)


def test_ameba_weighting_matches_published_discount() -> None:
    years = [2020, 2021, 2022, 2023, 2024, 2025, 2026, 2027, 2028, 2029, 2030]
    years += [2035, 2040, 2050, 2060]
    grid = build_time_grid(years, weighting="ameba", discount_rate=0.06)
    factor = {(s.year, s.month): s.discount_factor for s in grid.stages}
    # di_system / sum(gen x cost) of the published run, stages 1, 12, 133, 180
    assert factor[(2020, 1)] == pytest.approx(1.06 ** -(31 / 365))
    assert factor[(2020, 12)] == pytest.approx(1.06**-1)
    assert factor[(2035, 1)] == pytest.approx(0.5242, abs=1e-4)
    assert factor[(2060, 12)] == pytest.approx(1.06**-15)
    assert grid.capex_factor == pytest.approx(0.9735, abs=1e-4)
    # representative months: the days-weighted mean of their months
    quarters = build_time_grid(
        years, years=[2035], months=[1, 4, 7, 10], weighting="ameba", discount_rate=0.06
    )
    q1 = quarters.stages[0]
    assert q1.days == 90
    expected = (
        31 * factor[(2035, 1)] + 28 * factor[(2035, 2)] + 31 * factor[(2035, 3)]
    ) / 90
    assert q1.discount_factor == pytest.approx(expected)
    assert ameba_capex_factor(0.0) == pytest.approx(1.0)
    assert build_time_grid(years, weighting="modeled").capex_factor == 1.0


def test_ameba_weighting_scales_annual_costs(package_dir: Path) -> None:
    res = _run(package_dir, years=None, year_weighting="ameba")
    plain = _run(package_dir, years=None, year_weighting="modeled")
    factor = ameba_capex_factor(0.06)
    line = _by_name(res, "line_array")["L_NS_new"]
    assert line["annual_capcost"] == pytest.approx(200 * 1000 * crf(0.06, 40) * factor)
    gen, gen0 = (_by_name(r, "generator_array")["Gas_new"] for r in (res, plain))
    assert gen["fixed_om_cost"] == pytest.approx(gen0["fixed_om_cost"] * factor)
    stages = res.planning["simulation"]["stage_array"]
    # 2025 is the second modeled year of the tiny case: one year later
    assert stages[1]["discount_factor"] / stages[0]["discount_factor"] == (
        pytest.approx(1.06**-1)
    )


def test_off_hour_series_entries_ignored(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    path = root / f"{PREFIX}_max_pv_penetration.zip"
    path.unlink()
    (root / f"{PREFIX}_max_pv_penetration.csv").write_text(
        "name,time,value\nSEN,2020-01-01-00:00,50\nSEN,2025-01-01-00:05,70\n",
        encoding="utf-8",
    )
    ser = read_package(root).series("max_pv_penetration")
    assert ser is not None
    assert list(ser.frame["value"]) == [50.0]
    res = _run(root, years=None)
    cons = _by_name(res, "user_constraint_array")
    # the 2025 cap is still the 2020 one, as in the published run
    assert cons["max_pv_penetration_2025"]["expression"].startswith(
        "generator('PV_new').expmod <= 50,"
    )


def test_secondary_reserve_vre_rule(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    area = root / f"{PREFIX}_ControlArea.csv"
    frame = pd.read_csv(area)
    frame["rsreq_up"] = 60
    frame["rsreq_down"] = 60
    frame.to_csv(area, index=False)
    res = _run(root, years=None, secondary_reserve_vre=(0.1, 0.2))
    cons = _by_name(res, "user_constraint_array")
    up = cons["secondary_vre_up"]["expression"]
    assert up.startswith("sum(reserve_provision('Coal1_secondary'")
    assert ".up) - 0.1 * sum(generator(all : type = 'pv').generation)" in up
    assert " - 0.2 * sum(generator(all : type = 'wind').generation) >= 60" in up
    assert "secondary_vre_dn" in cons
    gens = _by_name(res, "generator_array")
    assert gens["PV_old"]["type"] == "pv"
    assert gens["Wind_new"]["type"] == "wind"
    assert "type" not in gens["Coal1"]
    # off by default; no rule without a secondary zone
    assert "secondary_vre_up" not in _by_name(_run(root), "user_constraint_array")
    bare = _run(package_dir, secondary_reserve_vre=(0.1, 0.2))
    assert "secondary_vre_up" not in _by_name(bare, "user_constraint_array")


def test_cli_vre_pair() -> None:
    from ameba2gtopt.main import _vre_pair  # pylint: disable=import-outside-toplevel

    assert _vre_pair("0.1,0.2") == (0.1, 0.2)
    with pytest.raises(argparse.ArgumentTypeError):
        _vre_pair("0.1")


def test_thermal_commitment(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _set(root, "ThermalGenerator", "pmin", {"Coal�1": 40})
    _set(root, "ThermalGenerator", "flex", {"Coal�1": "stage_block_scenario"})
    _set(root, "ThermalGenerator", "startcost", {"Coal�1": 5000})
    assert "commitment_array" not in _run(root).planning["system"]
    res = _run(root, thermal_commitment="mip")
    uc = _by_name(res, "commitment_array")
    assert set(uc) == {"Coal1_uc"}
    coal = uc["Coal1_uc"]
    gen = _by_name(res, "generator_array")["Coal1"]
    # the floor is derated like pmax: pmin / pmax of the generator row
    assert coal["pmin"] / 40.0 == pytest.approx(gen["pmax"] / 300.0)
    assert coal["commitment_period"] > 8760.0
    assert coal["startup_cost"] == 5000.0
    assert "relax" not in coal
    relaxed = _by_name(_run(root, thermal_commitment="relaxed"), "commitment_array")
    assert relaxed["Coal1_uc"]["relax"] is True


def test_sized_hydro_candidate_profile(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    conns = root / f"{PREFIX}_HydroConnection.csv"
    frame = pd.read_csv(conns)
    frame = frame[frame["name"] != "ww"]
    frame.loc[len(frame)] = ["in_new", "inflow", "Afl_RoR", "HG_new", 99999, 0]
    frame.to_csv(conns, index=False)
    _set(root, "HydroGenerator", "eff", {"Hid_new": 8, "Hydro_Dam": 1.5})
    res = _run(root, years=None)
    gens = _by_name(res, "generator_array")
    # no turbine, no junction: a generator whose profile is the inflow
    # share of the full-size plant (5 m³/s x 8 MW/(m³/s) / 80 MW)
    assert "Hid_new" in gens and "expmod" in gens["Hid_new"]
    assert "Hid_new" not in _by_name(res, "turbine_array")
    assert "HG_new" not in _by_name(res, "junction_array")
    assert "Afl_RoR->HG_new" not in _by_name(res, "flow_array")
    # constant inflow: a scalar profile, times the derating (0.9)
    prof = _by_name(res, "generator_profile_array")["Hid_new_prof"]["profile"]
    assert prof == pytest.approx(0.5 * 0.9)
    # a candidate fed by a waterway keeps its turbine
    assert "Hid_new" in _by_name(_run(package_dir, years=None), "turbine_array")


def test_ess_shorter_than_block_warns(
    package_dir: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level("WARNING", logger="ameba2gtopt"):
        _run(package_dir, years=None, hours_per_block=6)
    assert any(
        "ESS_4h: 4 h storage shorter than the 6 h blocks" in m for m in caplog.messages
    )
    caplog.clear()
    with caplog.at_level("WARNING", logger="ameba2gtopt"):
        _run(package_dir, years=None, hours_per_block=4)
    assert not any("ESS_4h: 4 h storage" in m for m in caplog.messages)


def test_sized_hydro_candidates_keep_table_order(
    package_dir: Path, tmp_path: Path
) -> None:
    """Generator uids of sized run-of-river candidates follow the input
    table, not the hash order of a ``set`` (PYTHONHASHSEED): two runs of
    the same package must write the same case."""
    root = _copy(package_dir, tmp_path)
    names = [f"Hid_c{i}" for i in (7, 2, 5, 0, 6, 3, 1, 4)]
    hgen = root / f"{PREFIX}_HydroGenerator.csv"
    frame = pd.read_csv(hgen, keep_default_na=False)
    template = frame[frame["name"] == "Hid_new"].iloc[0]
    for name in names:
        row = template.copy()
        row["name"], row["hydro_group_name"] = name, f"HG_{name}"
        frame.loc[len(frame)] = row
    frame.to_csv(hgen, index=False)
    groups = root / f"{PREFIX}_HydroGroup.csv"
    gframe = pd.read_csv(groups)
    for name in names:
        gframe.loc[len(gframe)] = [f"HG_{name}"]
    gframe.to_csv(groups, index=False)
    conns = root / f"{PREFIX}_HydroConnection.csv"
    cframe = pd.read_csv(conns)
    for name in names:
        cframe.loc[len(cframe)] = [
            f"in_{name}",
            "inflow",
            "Afl_RoR",
            f"HG_{name}",
            99999,
            0,
        ]
    cframe.to_csv(conns, index=False)
    res = _run(root, years=None)
    gens = [g["name"] for g in res.planning["system"]["generator_array"]]
    assert [g for g in gens if g in names] == names
    assert not any(
        names[0] in t["name"] for t in res.planning["system"].get("turbine_array", [])
    )


def test_thermal_commitment_times(package_dir: Path, tmp_path: Path) -> None:
    """AMEBA's minimum up / down times and shut-down cost go to the
    per-block commitment; a per-stage status (``stage_block_scenario``)
    has no inner transition, so it gets none."""
    root = _copy(package_dir, tmp_path)
    _set(root, "ThermalGenerator", "pmin", {"Coal�1": 40, "Odd": 10})
    _set(
        root,
        "ThermalGenerator",
        "flex",
        {"Coal�1": "flexible", "Odd": "stage_block_scenario"},
    )
    _set(root, "ThermalGenerator", "minuptime", {"Coal�1": 48, "Odd": 40})
    _set(root, "ThermalGenerator", "mindntime", {"Coal�1": 4, "Odd": 8})
    _set(root, "ThermalGenerator", "shutdncost", {"Coal�1": 700})
    uc = _by_name(_run(root, thermal_commitment="relaxed"), "commitment_array")
    coal, odd = uc["Coal1_uc"], uc["Odd_uc"]
    assert coal["min_up_time"] == 48.0
    assert coal["min_down_time"] == 4.0
    assert coal["shutdown_cost"] == 700.0
    assert "commitment_period" not in coal
    assert odd["commitment_period"] > 8760.0
    for key in ("min_up_time", "min_down_time", "shutdown_cost"):
        assert key not in odd
