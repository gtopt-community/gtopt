# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of pbcep2gtopt on a synthetic PB-CEP workbook."""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

import pytest

from gtopt_shared.system_builder import committed_pmin_violations

from pbcep2gtopt import CaseOptions, DatasetError, build_case, read_workbook, write_case
from pbcep2gtopt.__main__ import main
from pbcep2gtopt.tests._synthetic import make_workbook


@pytest.fixture
def workbook(tmp_path: Path) -> Path:
    return make_workbook(tmp_path / "pb.xlsx")


def test_read_workbook(workbook: Path) -> None:
    data = read_workbook(workbook)
    assert data.buses == ["b1", "b2", "b3", "DE", "BE"]
    assert data.hours == ["h01", "h02", "h03", "h04"]
    assert data.active_scenarios() == ["sc01", "sc02"]
    assert data.scenario_prob == {"sc01": 0.75, "sc02": 0.25, "sc03": 0.0}
    assert data.params["pENSCost"] == 8000.0
    assert data.params["pCO2Price"] == 100.0
    assert data.subperiods_per_hour == 2
    assert len(data.thermal) == 2 and len(data.storage) == 1 and len(data.res) == 3
    assert len(data.branches) == 4  # out-of-service branch skipped
    coal, gas = data.thermal
    assert coal.bus == "b1" and coal.tech == "Coal"
    assert coal.var_cost == pytest.approx(12.0)
    assert gas.var_cost == pytest.approx(1.5 + 10.0 * 8.0)
    assert gas.fix_cost == pytest.approx(5.0 * 8.0)
    assert gas.emission_rate == pytest.approx(57 * 10.0 / 1000.0)
    assert coal.start_cost(0) == 100.0 and coal.start_cost(1) == 300.0
    assert gas.start_cost(2) == 30.0 * 8.0
    assert data.series_for(data.demand, "b1", "sc02") == data.demand["b1"]["sc00"]
    assert data.series_for(data.res_output, "wind1", "sc01")[0] == pytest.approx(0.3)
    with pytest.raises(DatasetError, match="no series"):
        data.series_for({"x": {"sc01": [1.0]}}, "x", "sc09")


def test_read_workbook_range_buses_and_string_number(tmp_path: Path) -> None:
    p = make_workbook(tmp_path / "r.xlsx", buses_1_to_n=True, numeric_string=True)
    data = read_workbook(p)
    assert data.buses == ["1", "2", "3", "BE", "DE"]
    gas = next(u for u in data.thermal if u.name == "g_gas")
    assert gas.om_var_cost == pytest.approx(1.5)


def test_build_case_single_scenario(workbook: Path) -> None:
    data = read_workbook(workbook)
    data.scenario_prob["sc02"] = 0.0
    case = build_case(data, CaseOptions(name="s1"))
    sys = case["system"]
    assert (
        committed_pmin_violations(sys["generator_array"], sys["commitment_array"]) == []
    )
    gens = {g["name"]: g for g in sys["generator_array"]}
    # Expandable thermal plants have no fixed pmax cap (capacity bounds them).
    # One generator per unit: the cluster commits units, not the whole plant.
    assert "g_coal" not in gens
    assert [n for n in gens if n.startswith("g_coal")] == [
        "g_coal_u1",
        "g_coal_u2",
        "g_coal_u3",
    ]
    for k in (1, 2, 3):
        assert "pmax" not in gens[f"g_coal_u{k}"]
        assert gens[f"g_coal_u{k}"]["expcap"] == 100.0
        assert gens[f"g_coal_u{k}"]["expmod"] == 1
        assert gens[f"g_coal_u{k}"]["capacity"] == 0.0
        assert gens[f"g_coal_u{k}"]["annual_capcost"] == 40000.0
    assert gens["g_coal_u1"]["emission_rate"] == pytest.approx(100 * 12 / 1000.0)
    assert "pmax" not in gens["wind1"]
    assert "pmax" in gens["bio1"]
    assert gens["bio1"]["capacity"] == pytest.approx(30.0)
    assert gens["wind_mw"]["capacity"] == pytest.approx(85.0)

    zone = sys["reserve_zone_array"][0]
    assert "urreq_planes" not in zone
    assert zone["urreq"][0][0] == pytest.approx(0.05 * (100.0 + 50.0))
    assert zone["drreq"][0][3] == pytest.approx(0.05 * (130.0 + 65.0))

    ucs = {c["generator"]: c for c in sys["commitment_array"]}
    coal_uc = ucs["g_coal_u1"]
    assert coal_uc["pmin"] == 30.0
    assert coal_uc["hot_start_time"] == 5.0
    assert coal_uc["cold_start_time"] == 5.0 + 1e6
    assert coal_uc["startup_trajectory"] == [15.0]
    assert coal_uc["shutdown_trajectory"] == [15.0]
    gas_uc = ucs["g_gas_u1"]
    assert gas_uc["hot_start_time"] == 3.0 and gas_uc["cold_start_time"] == 10.0
    assert "startup_trajectory" not in gas_uc

    bats = sys["battery_array"]
    assert len(bats) == 1
    bat = bats[0]
    assert bat["energy_power_ratio"] == 4.0
    assert bat["expcap"] == 40.0 and bat["power_expcap"] == 10.0
    assert bat["input_efficiency"] == 0.9 and bat["output_efficiency"] == 1.0
    prov_gens = {p["generator"] for p in sys["reserve_provision_array"]}
    assert "bat1_gen" in prov_gens and "g_coal_u3" in prov_gens

    demands = {d["name"]: d for d in sys["demand_array"]}
    assert demands["d_b1"]["lmax"][0] == [100.0, 110.0, 120.0, 130.0]
    # Power.* columns are demands: +60 MW at BE leaves the system, -40 MW at
    # DE enters it
    assert demands["exp_BE"]["lmax"][0] == [60.0, 60.0, 60.0, 60.0]
    assert "imp_BE" not in gens and "exp_DE" not in demands
    assert gens["imp_DE"]["pmax"] == 40.0
    assert case["options"]["model_options"]["demand_fail_cost"] == 8000.0
    assert case["options"]["model_options"]["uc_formulation"] == "energy_block"


def test_build_case_multi_scenario_and_subperiods(workbook: Path) -> None:
    data = read_workbook(workbook)
    case = build_case(data, CaseOptions(name="m2", subperiods=2))
    sys = case["system"]
    assert len(case["simulation"]["block_array"]) == 8
    assert case["simulation"]["block_array"][0]["duration"] == 0.5
    assert len(case["simulation"]["scenario_array"]) == 2

    zone = sys["reserve_zone_array"][0]
    assert zone["urreq_planes"] == [{"alpha": 0.0, "demand_coef": 0.05}]
    assert zone["drreq_planes"] == [{"alpha": 0.0, "demand_coef": 0.05}]
    assert zone["demand_load_factor"] == 1.0
    assert zone["demands"] == ["d_b1", "d_b3"]
    assert {p["generator"] for p in sys["generator_profile_array"]} >= {"imp_DE"}

    demands = {d["name"]: d for d in sys["demand_array"]}
    assert "lmax" not in demands["d_b1"]
    assert demands["d_b1"]["capacity"] == pytest.approx(131.0)
    assert demands["d_b1"]["fcost"] == 0.0
    dp = {p["demand"]: p for p in sys["demand_profile_array"]}
    assert dp["d_b1"]["scost"] == 8000.0
    assert len(dp["d_b1"]["profile"]) == 2
    assert dp["d_b1"]["profile"][0][0][0] == pytest.approx(101.0 / 131.0)
    assert dp["d_b1"]["profile"][0][0][1] == pytest.approx(111.0 / 131.0)

    gp = {p["generator"]: p for p in sys["generator_profile_array"]}
    assert len(gp["wind1"]["profile"]) == 2
    assert gp["wind1"]["scost"] == 5.0
    assert gp["wind1"]["profile"][0][0] == pytest.approx([0.31, 0.36, 0.41, 0.46])
    assert gp["wind_mw"]["profile"][0][0] == pytest.approx(
        [70 / 85, 75 / 85, 80 / 85, 1.0]
    )

    # Single scenario from subperiods keeps inline schedules.
    data.scenario_prob["sc02"] = 0.0
    s1 = build_case(data, CaseOptions(name="s1sp", subperiods=2))
    d1 = {d["name"]: d for d in s1["system"]["demand_array"]}
    assert d1["d_b1"]["lmax"][0][:2] == [101.0, 111.0]


def test_build_case_options(workbook: Path) -> None:
    data = read_workbook(workbook)
    c = build_case(
        data,
        CaseOptions(
            name="opt",
            investment=False,
            formulation="power",
            demand_fail_cost=1234.0,
            reserve_shortage_cost=99.0,
        ),
    )
    assert c["options"]["model_options"]["uc_formulation"] == "power_based"
    assert c["options"]["model_options"]["demand_fail_cost"] == 1234.0
    assert c["system"]["reserve_zone_array"][0]["urcost"] == 99.0
    for g in c["system"]["generator_array"]:
        assert "expcap" not in g
    assert c["system"]["battery_array"][0]["input_efficiency"] == 0.9

    c2 = build_case(data, CaseOptions(relax_uc=True, relax_investment=True))
    assert all(uc.get("relax") is True for uc in c2["system"]["commitment_array"])
    assert "integer_expmod" not in c2["system"]["generator_array"][0]

    with pytest.raises(ValueError, match="subperiods"):
        build_case(data, CaseOptions(subperiods=3))
    data.subperiod_demand = {}
    with pytest.raises(ValueError, match="DemIG_sp"):
        build_case(data, CaseOptions(subperiods=2))
    data = read_workbook(workbook)
    data.scenario_prob = {}
    with pytest.raises(ValueError, match="no scenario"):
        build_case(data, CaseOptions())
    with pytest.raises(ValueError, match="formulation"):
        build_case(read_workbook(workbook), CaseOptions(formulation="bad"))


def test_edge_branches(workbook: Path) -> None:
    from dataclasses import replace

    from pbcep2gtopt._case import _aggregate, _thermal_commitment

    with pytest.raises(ValueError, match="not divisible"):
        _aggregate([1.0, 2.0, 3.0], 2)
    assert _aggregate([1.0, 3.0, 2.0, 4.0], 2) == [2.0, 3.0]

    data = read_workbook(workbook)
    coal = data.thermal[0]
    # Missing SU2 threshold -> hot_time = min_down + 1; cold < hot -> clamped.
    u1 = replace(coal, down_times_for_su=(2.0, None, 1.0), su_costs=(10.0, 20.0, 5.0))
    uc1 = _thermal_commitment(u1, CaseOptions())
    assert uc1["hot_start_time"] == 3.0 and uc1["cold_start_time"] == 3.0
    # SU2 threshold <= min_down -> bumped above min_down; fractional SUduration -> no trajectory.
    u2 = replace(
        coal, down_times_for_su=(2.0, 1.0, None), su_durations=(1.5, None, None)
    )
    uc2 = _thermal_commitment(u2, CaseOptions())
    assert uc2["hot_start_time"] == 3.0
    assert "startup_trajectory" not in uc2

    # Disabled units and zero-module storage are skipped.
    data.thermal[0] = replace(data.thermal[0], enable=False)
    data.storage[0] = replace(data.storage[0], max_invest=5.0)  # < CapStepSize (10)
    data.res[1] = replace(data.res[1], enable=False)
    c = build_case(data, CaseOptions())
    names = [g["name"] for g in c["system"]["generator_array"]]
    assert "g_coal" not in names and "bio1" not in names
    assert not c["system"]["battery_array"]

    # RES with UseProfile=1 but no Pw.* column fails with a clear error.
    data2 = read_workbook(workbook)
    data2.res_output.pop("wind1")
    with pytest.raises(ValueError, match="no Pw.* column"):
        build_case(data2, CaseOptions())

    # A border without interchange adds no element.
    data3 = read_workbook(workbook)
    data3.demand["BE"]["sc00"] = [0.0] * 4
    c3 = build_case(data3, CaseOptions())
    assert "imp_BE" not in [g["name"] for g in c3["system"]["generator_array"]]
    assert "exp_BE" not in [d["name"] for d in c3["system"]["demand_array"]]

    # All-zero load across scenarios falls back to capacity 1.0.
    data4 = read_workbook(workbook)
    data4.demand["b1"]["sc00"] = [0.0] * 4
    c4 = build_case(data4, CaseOptions())
    d_b1 = next(d for d in c4["system"]["demand_array"] if d["name"] == "d_b1")
    assert d_b1["capacity"] == 1.0


def test_reader_errors(tmp_path: Path, workbook: Path) -> None:
    with pytest.raises(DatasetError, match="not found"):
        read_workbook(tmp_path / "missing.xlsx")

    import openpyxl

    wb = openpyxl.load_workbook(workbook)
    wb.remove(wb["Storage"])
    p1 = tmp_path / "nosheet.xlsx"
    wb.save(p1)
    with pytest.raises(DatasetError, match="missing sheets"):
        read_workbook(p1)

    wb = openpyxl.load_workbook(workbook)
    wb["Generation"]["F11"] = "not_a_number"
    p2 = tmp_path / "badnum.xlsx"
    wb.save(p2)
    with pytest.raises(DatasetError, match="non-numeric"):
        read_workbook(p2)

    wb = openpyxl.load_workbook(workbook)
    wb["Generation"]["I11"] = None
    p3 = tmp_path / "nonum.xlsx"
    wb.save(p3)
    with pytest.raises(DatasetError, match="missing numeric"):
        read_workbook(p3)

    wb = openpyxl.load_workbook(workbook)
    wb["Indices&Param"]["F20"] = "ghost"
    p4 = tmp_path / "noghost.xlsx"
    wb.save(p4)
    with pytest.raises(DatasetError, match="missing from gi"):
        read_workbook(p4)

    wb = openpyxl.load_workbook(workbook)
    wb["Indices&Param"]["D44"] = "bad_prob"
    p5 = tmp_path / "badprob.xlsx"
    wb.save(p5)
    with pytest.raises(DatasetError, match="bad pScenProb"):
        read_workbook(p5)

    wb = openpyxl.load_workbook(workbook)
    wb["Storage"]["H8"] = "1e999"
    p6 = tmp_path / "inf.xlsx"
    wb.save(p6)
    with pytest.raises(DatasetError, match="non-finite"):
        read_workbook(p6)

    wb = openpyxl.load_workbook(workbook)
    wb["Storage"]["H8"] = True
    p7 = tmp_path / "bool.xlsx"
    wb.save(p7)
    with pytest.raises(DatasetError, match="non-numeric"):
        read_workbook(p7)

    wb = openpyxl.load_workbook(workbook)
    for row in wb["Generation"].iter_rows(min_row=8, max_row=8):
        for cell in row:
            if cell.value == "MaxProd":
                cell.value = "WrongHeader"
    p8 = tmp_path / "nohdr.xlsx"
    wb.save(p8)
    with pytest.raises(DatasetError, match="header row not found"):
        read_workbook(p8)

    wb = openpyxl.load_workbook(workbook)
    wb["Storage"]["C9"] = "ghost_sto"
    wb["Storage"]["D9"] = 1
    p9 = tmp_path / "ghoststo.xlsx"
    wb.save(p9)
    with pytest.raises(DatasetError, match="storage unit 'ghost_sto'"):
        read_workbook(p9)

    wb = openpyxl.load_workbook(workbook)
    wb["RES"]["C11"] = "ghost_res"
    wb["RES"]["D11"] = 1
    p10 = tmp_path / "ghostres.xlsx"
    wb.save(p10)
    with pytest.raises(DatasetError, match="RES unit 'ghost_res'"):
        read_workbook(p10)

    wb = openpyxl.load_workbook(workbook)
    wb["Network"]["C5"] = "BadFrom"
    p11 = tmp_path / "nonet.xlsx"
    wb.save(p11)
    with pytest.raises(DatasetError, match="Network header"):
        read_workbook(p11)

    wb = openpyxl.load_workbook(workbook)
    wb["DemandReserveIG"]["D5"] = "BadSeries"
    wb["DemandReserveIG"]["E5"] = None
    wb["DemandReserveIG"]["F5"] = None
    wb["DemandReserveIG"]["G5"] = None
    wb["DemandReserveIG"]["H5"] = None
    wb["DemandReserveIG"]["I5"] = None
    wb["DemandReserveIG"]["J5"] = None
    wb["DemandReserveIG"]["K5"] = None
    p12 = tmp_path / "noseries.xlsx"
    wb.save(p12)
    with pytest.raises(DatasetError, match="series header row"):
        read_workbook(p12)

    from pbcep2gtopt._reader import _int, _num, _parse_params

    assert _num("  ", "ctx", default=2.5) == 2.5
    assert _int(None, "ctx", default=4) == 4
    with pytest.raises(DatasetError, match="bad pScenProb"):
        _parse_params([["pScenProb", "('sc01')", 1]])


def test_cli_and_gtopt_solve(workbook: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    assert main([str(workbook), "-o", str(out), "--no-case-credential"]) == 0
    payload = json.loads((out / "pbcep_pb.json").read_text(encoding="utf-8"))
    assert payload["system"]["name"] == "pbcep_pb"
    assert (out / "gtopt_case.cred.json").exists() is False

    assert main([str(tmp_path / "none.xlsx"), "-o", str(out)]) == 2
    assert main([str(workbook), "--subperiods", "5", "-o", str(out)]) == 2

    path = write_case(payload, tmp_path / "w", credential=False)
    assert path.is_file()

    gtopt = shutil.which("gtopt")
    if gtopt is None:
        pytest.skip("gtopt binary not on PATH")
    run = subprocess.run(
        [
            gtopt,
            str(path),
            "--output-directory",
            str(tmp_path / "res"),
            "--solver",
            "highs",
            "--quiet",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stderr
    sol = (tmp_path / "res" / "solution.csv").read_text(encoding="utf-8")
    assert "optimal" in sol


@pytest.mark.parametrize(
    ("argv", "flag"),
    [
        (["--subperiods", "5"], "--subperiods"),
        (["--subperiods", "0"], "--subperiods"),
        (["--scale-objective", "nan"], "--scale-objective"),
        (["--scale-objective", "0"], "--scale-objective"),
        (["--demand-fail-cost", "inf"], "--demand-fail-cost"),
        (["--reserve-shortage-cost", "-1"], "--reserve-shortage-cost"),
    ],
)
def test_check_options_rejects_out_of_range(
    argv: list[str], flag: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects, or wrote as NaN: now rc 2 naming the option, without reading
    the input."""
    with pytest.raises(SystemExit) as exc:
        main(["no.xlsx", *argv, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_accepts_valid(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(["no.xlsx", "--subperiods", "4", "--check-options"])
    assert exc.value.code == 0, capsys.readouterr().err


def test_noload_cost_includes_noload_co2(workbook: Path) -> None:
    """--noload-co2: noload_cost = fuel part + CO2 part of the no-load heat;
    default: the fuel part only, as in eq. (1) of the paper."""
    data = read_workbook(workbook)
    co2 = data.params["pCO2Price"]
    case = build_case(data, CaseOptions(name="nl", noload_co2=True))
    by_gen = {c["generator"]: c for c in case["system"]["commitment_array"]}
    checked = 0
    for u in data.thermal:
        unit = u.name if u.name in by_gen else f"{u.name}_u1"
        if not u.enable or unit not in by_gen:
            continue
        fuel = u.inter_var_cost * u.fuel_cost
        expected = fuel + co2 * u.co2_kg_per_gj * u.inter_var_cost / 1000.0
        assert by_gen[unit]["noload_cost"] == pytest.approx(expected), u.name
        checked += u.inter_var_cost > 0 and u.co2_kg_per_gj > 0
    assert checked, "the synthetic workbook has no unit with no-load CO2"
    fuel_part = {
        u.name: u.inter_var_cost * u.fuel_cost for u in data.thermal if u.enable
    }

    def check_fuel_only(opts: CaseOptions) -> None:
        for c in build_case(data, opts)["system"]["commitment_array"]:
            plant = c["generator"].split("_u")[0]
            assert c["noload_cost"] == pytest.approx(fuel_part[plant])

    check_fuel_only(CaseOptions(name="paper"))
    # without a CO2 price the option changes nothing
    data.params["pCO2Price"] = 0.0
    check_fuel_only(CaseOptions(name="nl0", noload_co2=True))


def test_cluster_units_existing_and_candidates(workbook: Path) -> None:
    """Existing units keep their capacity; only the missing ones are built."""
    from dataclasses import replace

    data = read_workbook(workbook)
    data.thermal[0] = replace(data.thermal[0], ini_units=1, max_units=3)
    sys = build_case(data, CaseOptions())["system"]
    gens = {g["name"]: g for g in sys["generator_array"]}
    ucs = {c["generator"]: c for c in sys["commitment_array"]}
    assert gens["g_coal_u1"]["capacity"] == 100.0
    assert "expcap" not in gens["g_coal_u1"]
    assert ucs["g_coal_u1"]["initial_status"] == 1
    for k in (2, 3):
        assert gens[f"g_coal_u{k}"]["capacity"] == 0.0
        assert gens[f"g_coal_u{k}"]["expmod"] == 1
        assert ucs[f"g_coal_u{k}"]["initial_status"] == 0
    # without investment only the existing unit is left, under the plant name
    sys = build_case(data, CaseOptions(investment=False))["system"]
    assert [
        g["name"] for g in sys["generator_array"] if g["name"].startswith("g_coal")
    ] == ["g_coal"]


def test_reserve_ramp_coupling(workbook: Path) -> None:
    """--reserve-ramp-coupling writes the delivery time on every unit."""
    data = read_workbook(workbook)

    def minutes(opts: CaseOptions) -> set[float | None]:
        ucs = build_case(data, opts)["system"]["commitment_array"]
        return {c.get("reserve_ramp_minutes") for c in ucs}

    assert minutes(CaseOptions()) == {None}
    assert minutes(CaseOptions(reserve_ramp_coupling=True)) == {5.0}
    assert minutes(CaseOptions(reserve_ramp_coupling=True, reserve_minutes=0.0)) == {
        None
    }
    flags = [str(workbook), "--check-options", "--reserve-ramp-coupling"]
    with pytest.raises(SystemExit) as ok:
        main(flags)
    assert ok.value.code == 0
    with pytest.raises(SystemExit) as bad:
        main([*flags, "--reserve-minutes", "0"])
    assert bad.value.code != 0


def test_reserve_limited_by_ramp_and_energy(workbook: Path) -> None:
    """Offers are what a unit ramps in tau minutes; storage also needs energy."""
    from dataclasses import replace

    data = read_workbook(workbook)
    data.thermal[0] = replace(data.thermal[0], ramp_up=60.0, ramp_down=36.0)
    data.storage[0] = replace(data.storage[0], ramp_up=2.0, ramp_down=24.0)

    def offers(minutes: float) -> dict[str, dict]:
        sys = build_case(data, CaseOptions(reserve_minutes=minutes))["system"]
        assert sys["battery_array"][0]["reserve_sustain_hours"] == 2.0
        assert sys["battery_array"][0]["reserve_discharge_credit"] is True
        return {p["generator"]: p for p in sys["reserve_provision_array"]}

    tau5 = offers(5.0)
    assert tau5["g_coal_u1"]["urmax"] == pytest.approx(5.0)
    assert tau5["g_coal_u1"]["drmax"] == pytest.approx(3.0)
    assert tau5["bat1_gen"]["ur_capacity_factor"] == pytest.approx(2.0 / 12.0)
    assert tau5["bat1_gen"]["dr_capacity_factor"] == 1.0
    free = offers(0.0)
    assert free["g_coal_u1"]["urmax"] == free["g_coal_u1"]["drmax"] == 70.0
    assert "ur_capacity_factor" not in free["bat1_gen"]


@pytest.mark.parametrize("two_scenarios", [False, True])
def test_border_interchange_keeps_both_signs(
    workbook: Path, two_scenarios: bool
) -> None:
    """[regresión] The hours of the minority sign were clipped to 0 (GB of
    the NL-2040 workbook spans -1000 .. +1000 MW)."""
    data = read_workbook(workbook)
    if not two_scenarios:
        data.scenario_prob["sc02"] = 0.0
    signed = [50.0, -20.0, 0.0, -80.0]
    data.demand["BE"]["sc00"] = signed
    sys = build_case(data, CaseOptions())["system"]
    imp = next(g for g in sys["generator_array"] if g["name"] == "imp_BE")
    prof = next(p for p in sys["generator_profile_array"] if p["generator"] == "imp_BE")
    exp = next(d for d in sys["demand_array"] if d["name"] == "exp_BE")
    for sc in range(2 if two_scenarios else 1):
        if two_scenarios:
            dp = next(p for p in sys["demand_profile_array"] if p["demand"] == "exp_BE")
            load = [exp["capacity"] * x for x in dp["profile"][sc][0]]
        else:
            load = exp["lmax"][0]
        inj = [imp["pmax"] * x for x in prof["profile"][sc][0]]
        assert [a - b for a, b in zip(load, inj, strict=True)] == pytest.approx(signed)


def test_single_line_load_bus_stays_a_load(workbook: Path) -> None:
    """[regresión] A load bus with one line and no unit (bus 117 of the
    IEEE-118 workbook) became a free generator: only the named border buses
    carry an interchange, so the demand equals the sum of the sheet."""
    from dataclasses import replace

    data = read_workbook(workbook)
    data.scenario_prob["sc02"] = 0.0
    data.buses = ["117" if b == "BE" else b for b in data.buses]
    data.branches = [
        replace(br, bus_from="117") if br.bus_from == "BE" else br
        for br in data.branches
    ]
    data.demand["117"] = data.demand.pop("BE")
    sys = build_case(data, CaseOptions())["system"]
    assert "imp_117" not in [g["name"] for g in sys["generator_array"]]
    served = sum(sum(d["lmax"][0]) for d in sys["demand_array"])
    # b1 100+110+120+130, b3 50+55+60+65, bus 117 4 x 60 MWh; DE is an import
    assert served == pytest.approx(460.0 + 230.0 + 240.0)
    # and it takes the 5 % secondary reserve like every load
    assert sys["reserve_zone_array"][0]["urreq"][0][0] == pytest.approx(
        0.05 * (100.0 + 50.0 + 60.0)
    )

    data.demand["117"]["sc00"] = [60.0, 60.0, -1.0, 60.0]
    with pytest.raises(ValueError, match="negative demand at bus '117'"):
        build_case(data, CaseOptions())
