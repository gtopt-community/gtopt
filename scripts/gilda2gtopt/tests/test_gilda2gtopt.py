# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gilda2gtopt: mapping, the gilda-opts example cases, parity.

Parity chain for every convertible case: gilda-opts' own objective
(solved with gilda-opts + GLPK, recorded in ``GILDA_OPTS_OBJECTIVES``)
== the scipy-HiGHS mirror of its LP (``_reference``) == the gtopt solve
of the converted planning (when a compiled gtopt is available).
"""

from __future__ import annotations

import copy
import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gilda2gtopt import UNSUPPORTED_ELEMENTS, GildaUnsupported, convert_case
from gilda2gtopt.main import main
from gilda2gtopt.tests._reference import reference_objective
from gtopt_shared.solution_csv import parse_solution_csv
from gtopt_shared.testing.built_gtopt import resolve_built_gtopt

CASES = Path(__file__).resolve().parent.parent / "cases"
GILDA_OPTS = CASES / "gilda_opts"

#: Objectives gilda-opts itself reports (gilda-opts 1d2a6ba, GLPK via
#: pyomo; ``notariff``: every grid ``power_tariff`` set to 0;
#: ``subset``: the TSSA / CESA / EV lists removed).  The first two match
#: the closed forms asserted in gilda-opts' own tests
#: (test_case_demand_grid.py, test_case_demand_grid_local_source.py).
GILDA_OPTS_OBJECTIVES: dict[str, float] = {
    "demand_grid": 15130.0,
    "demand_grid:notariff": 130.0,
    "demand_grid_local_source": 14894.0,
    "demand_grid_local_source:notariff": -106.0,
    "tssa": 0.0,
    "full_day:subset": 105.85,
    "fullweek:subset": 323.018081812,
    "demand_grid_tssa_bess:subset": 27673.5,
    "demand_grid_tssa_bess:subset:notariff": 173.5,
    "gilda_min": -117.325,
}

#: gilda-opts example case -> an element GildaUnsupported names for it.
UNSUPPORTED_CASES: dict[str, str] = {
    "demand_grid_tssa": "tssas",
    "demand_grid_tssa_2": "tssas",
    "demand_grid_tssa_3": "tssas",
    "demand_grid_tssa_bess": "tssas",
    "full_day": "cesas",
    "fullweek": "electric_cars",
    "srts_grid": "srtss",
    "srts_grid_pc": "thermal_units",
}
#: Converted as shipped -> needs drop_unsupported_costs (power_tariff).
CONVERTED_CASES = {
    "tssa": False,
    "demand_grid": True,
    "demand_grid_local_source": True,
}
#: Converted after removing the TSSA / CESA / EV lists -> needs the drop.
#: (full_day / fullweek carry a power_tariff that does not bind at the
#: optimum: gilda-opts reports the same objective with it set to 0.)
SUBSET_CASES = {
    "full_day": True,
    "fullweek": True,
    "demand_grid_tssa_bess": True,
}


def _load(path: Path) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


def _gilda(name: str) -> dict[str, Any]:
    return _load(GILDA_OPTS / f"{name}.json")


def _subset(name: str) -> dict[str, Any]:
    case = _gilda(name)
    for key in ("tssas", "cesas", "electric_cars"):
        case.pop(key, None)
    return case


def _no_tariff(case: dict[str, Any]) -> dict[str, Any]:
    out = copy.deepcopy(case)
    for grid in out.get("grids", []):
        grid["power_tariff"] = 0
    return out


# ---------------------------------------------------------------------------
# mapping
# ---------------------------------------------------------------------------


def test_convert_min_structure() -> None:
    planning, warnings = convert_case(_load(CASES / "gilda_min.json"))
    assert not warnings

    system = planning["system"]
    assert [b["name"] for b in system["bus_array"]] == ["home"]

    gens = {g["name"]: g for g in system["generator_array"]}
    assert set(gens) == {"g1_grid_buy", "pv1_pv"}
    assert gens["g1_grid_buy"]["gcost"] == [[11.0, 12.0, 13.0, 14.0]]
    assert gens["g1_grid_buy"]["pmax"] == [[30.0, 30.0, 30.0, 30.0]]

    profiles = system["generator_profile_array"]
    assert len(profiles) == 1
    assert profiles[0]["profile"] == [[[0.0, 1.0, 0.0, 0.5]]]

    demands = {d["name"]: d for d in system["demand_array"]}
    assert set(demands) == {"d1", "g1_grid_sell"}
    assert demands["d1"]["forced"] is True
    assert demands["d1"]["lmax"] == [[1.0, 2.0, 3.0, 4.0]]
    assert demands["g1_grid_sell"]["sink_price"] == [[5.0, 6.0, 7.0, 8.0]]
    assert demands["g1_grid_sell"]["lmax"] == [[30.0, 30.0, 30.0, 30.0]]

    (battery,) = system["battery_array"]
    assert battery["emax"] == [[20.0, 20.0, 20.0, 20.0]]
    assert battery["pmax_charge"] == 2.5
    assert battery["input_efficiency"] == 0.9
    assert battery["discharge_cost"] == [[0.0] * 4]

    sim = planning["simulation"]
    assert [b["duration"] for b in sim["block_array"]] == [1.0] * 4
    assert sim["stage_array"][0]["count_block"] == 4


def test_block_durations_shorthand() -> None:
    planning, _ = convert_case(_gilda("tssa"))
    blocks = planning["simulation"]["block_array"]
    assert len(blocks) == 24 and blocks[-1]["uid"] == 24
    gens = planning["system"]["generator_array"]
    assert len(gens) == 1
    gen = gens[0]
    # buy 150 + emission_cost 50 * emission factor
    assert gen["gcost"][0][0] == pytest.approx(150 + 50 * 291.2932185337061)
    assert not planning["system"]["demand_array"]


def test_discount_scales_every_cost() -> None:
    case = _load(CASES / "gilda_min.json")
    for block, factor in zip(case["blocks"], (1.0, 0.5, 0.25, 2.0), strict=True):
        block["discount"] = factor
    case["besss"][0]["discharge_cost"] = 2.0
    case["demands"][0]["cfail_sched"] = 100.0
    planning, _ = convert_case(case)
    system = planning["system"]
    gens = {g["name"]: g for g in system["generator_array"]}
    assert gens["g1_grid_buy"]["gcost"] == [[11.0, 6.0, 3.25, 28.0]]
    demands = {d["name"]: d for d in system["demand_array"]}
    assert demands["g1_grid_sell"]["sink_price"] == [[5.0, 3.0, 1.75, 16.0]]
    assert demands["d1"]["fcost"] == [[100.0, 50.0, 25.0, 200.0]]
    assert "forced" not in demands["d1"] and "lmin" not in demands["d1"]
    assert system["battery_array"][0]["discharge_cost"] == [[2.0, 1.0, 0.5, 4.0]]


def test_mixed_cfail_forces_the_unpriced_blocks() -> None:
    case = _load(CASES / "gilda_min.json")
    case["demands"][0]["cfail_sched"] = [100, -1, 0, 50]
    planning, _ = convert_case(case)
    demand = planning["system"]["demand_array"][0]
    assert demand["fcost"] == [[100.0, 0.0, 0.0, 50.0]]
    assert demand["lmin"] == [[0.0, 2.0, 3.0, 0.0]]


def test_sell_column_only_where_the_price_is_positive() -> None:
    case = _load(CASES / "gilda_min.json")
    case["grids"][0]["energy_sell_price_sched"] = [0, 6]  # short list
    case["grids"][0]["injection_profile_sched"] = 0.5
    planning, _ = convert_case(case)
    sink = planning["system"]["demand_array"][1]
    assert sink["lmax"] == [[0.0, 15.0, 0.0, 0.0]]
    assert sink["sink_price"] == [[0.0, 6.0, 0.0, 0.0]]


def test_battery_symmetric_flow_and_efficiency_fallbacks() -> None:
    case = _load(CASES / "gilda_min.json")
    bess = case["besss"][0]
    for key in ("max_flow_in", "max_flow_out", "efficiency_in"):
        del bess[key]
    bess["max_flow"] = 4.0
    bess["efficiency"] = 0.8
    bess["efficiency_out"] = -1  # gilda: negative -> the symmetric value
    (battery,) = convert_case(case)[0]["system"]["battery_array"]
    assert battery["pmax_charge"] == battery["pmax_discharge"] == 4.0
    assert battery["input_efficiency"] == battery["output_efficiency"] == 0.8


def test_power_tariff_raises_unless_dropped() -> None:
    case = _gilda("demand_grid")
    with pytest.raises(GildaUnsupported, match="power_tariff"):
        convert_case(case)
    _, warnings = convert_case(case, drop_unsupported_costs=True)
    assert len(warnings) == 1 and "power_tariff 5000" in warnings[0]


def test_power_tariff_without_power_factor_is_inert() -> None:
    # gilda adds the priced peak column but no row binds it: optimum 0.
    case = _gilda("demand_grid")
    case["grids"][0]["power_factor_sched"] = 0
    assert not convert_case(case)[1]


def test_efin_price_raises_unless_dropped() -> None:
    case = _load(CASES / "gilda_min.json")
    case["besss"][0]["efin_price"] = 3.0
    with pytest.raises(GildaUnsupported, match="efin_price"):
        convert_case(case)
    _, warnings = convert_case(case, drop_unsupported_costs=True)
    assert any("efin_price 3" in w for w in warnings)


@pytest.mark.parametrize("key", sorted(UNSUPPORTED_ELEMENTS))
def test_each_unsupported_element_is_named(key: str) -> None:
    case = _load(CASES / "gilda_min.json")
    case[key] = [{"uid": 1, "name": "x", "bus_uid": 1}]
    with pytest.raises(GildaUnsupported, match=f"'{key}'"):
        convert_case(case)


def test_unsupported_tssa_case() -> None:
    with pytest.raises(GildaUnsupported, match="tssas"):
        convert_case(_load(CASES / "gilda_min_tssa.json"))


@pytest.mark.parametrize(
    ("case", "error"),
    [
        ({"buses": [{"uid": 1, "name": "b"}]}, "no blocks"),
        ({"block_durations": [], "buses": []}, "no blocks"),
        ({"block_durations": [1]}, "no buses"),
        (
            {
                "block_durations": [1],
                "buses": [{"uid": 1, "name": "b"}],
                "demands": [{"uid": 1, "name": "d", "bus_uid": 7}],
            },
            "unknown bus uid 7",
        ),
    ],
)
def test_malformed_cases(case: dict[str, Any], error: str) -> None:
    with pytest.raises(GildaUnsupported, match=error):
        convert_case(case)


def test_default_system_name() -> None:
    planning, _ = convert_case(
        {"block_durations": [1], "buses": [{"uid": 1, "name": "b"}]}
    )
    assert planning["system"]["name"] == "gilda"


# ---------------------------------------------------------------------------
# the gilda-opts example cases
# ---------------------------------------------------------------------------


def test_every_shipped_gilda_opts_case_is_classified() -> None:
    shipped = {p.stem for p in GILDA_OPTS.glob("*.json")}
    assert shipped == set(UNSUPPORTED_CASES) | set(CONVERTED_CASES)
    assert set(SUBSET_CASES) <= set(UNSUPPORTED_CASES)


@pytest.mark.parametrize(("name", "element"), sorted(UNSUPPORTED_CASES.items()))
def test_gilda_opts_unsupported_cases_name_the_element(name: str, element: str) -> None:
    with pytest.raises(GildaUnsupported, match=f"'{element}'"):
        convert_case(_gilda(name), drop_unsupported_costs=True)


def _reference_cases() -> list[tuple[str, dict[str, Any]]]:
    out = [
        ("gilda_min", _load(CASES / "gilda_min.json")),
        ("tssa", _gilda("tssa")),
        ("demand_grid", _gilda("demand_grid")),
        ("demand_grid:notariff", _no_tariff(_gilda("demand_grid"))),
        ("demand_grid_local_source", _gilda("demand_grid_local_source")),
        (
            "demand_grid_local_source:notariff",
            _no_tariff(_gilda("demand_grid_local_source")),
        ),
        ("full_day:subset", _subset("full_day")),
        ("fullweek:subset", _subset("fullweek")),
        ("demand_grid_tssa_bess:subset", _subset("demand_grid_tssa_bess")),
        (
            "demand_grid_tssa_bess:subset:notariff",
            _no_tariff(_subset("demand_grid_tssa_bess")),
        ),
    ]
    assert {k for k, _ in out} == set(GILDA_OPTS_OBJECTIVES)
    return out


@pytest.mark.parametrize(("key", "case"), _reference_cases())
def test_reference_mirror_matches_gilda_opts(key: str, case: dict[str, Any]) -> None:
    assert reference_objective(case) == pytest.approx(
        GILDA_OPTS_OBJECTIVES[key], rel=1e-9, abs=1e-9
    )


def _parity_cases() -> list[tuple[str, dict[str, Any], bool]]:
    """(id, gilda case, drop_unsupported_costs) of every convertible case."""
    out: list[tuple[str, dict[str, Any], bool]] = [
        ("gilda_min", _load(CASES / "gilda_min.json"), False)
    ]
    out += [(n, _gilda(n), drop) for n, drop in CONVERTED_CASES.items()]
    out += [(f"{n}:subset", _subset(n), drop) for n, drop in SUBSET_CASES.items()]
    # synthetic: block discounts, a discharge cost and per-block cfail
    # with forced (cfail <= 0) blocks, loads above the grid capacity
    case = _load(CASES / "gilda_min.json")
    for block, factor in zip(case["blocks"], (1.0, 0.9, 0.8, 0.7), strict=True):
        block["discount"] = factor
    case["besss"][0]["discharge_cost"] = 0.5
    case["demands"][0]["cfail_sched"] = [-1, 8, 30, 9]
    case["demands"][0]["load_sched"] = [1, 25, 3, 40]
    out.append(("gilda_min:discount_cfail", case, False))
    return out


def _expected(case: dict[str, Any], drop: bool) -> float:
    return reference_objective(_no_tariff(case) if drop else case)


@pytest.mark.parametrize(("key", "case", "drop"), _parity_cases())
def test_convertible_cases_warn_only_when_dropping(
    key: str, case: dict[str, Any], drop: bool
) -> None:
    planning, warnings = convert_case(case, drop_unsupported_costs=drop)
    assert bool(warnings) == drop, key
    assert planning["system"]["bus_array"]
    if drop:
        with pytest.raises(GildaUnsupported):
            convert_case(case)


@pytest.fixture(name="gtopt_bin")
def _gtopt_bin() -> Path:
    binary = resolve_built_gtopt()
    if binary is None:
        pytest.skip("compiled gtopt not available (set GTOPT_BIN)")
    return binary


@pytest.mark.parametrize(("key", "case", "drop"), _parity_cases())
def test_gtopt_parity(
    gtopt_bin: Path, tmp_path: Path, key: str, case: dict[str, Any], drop: bool
) -> None:
    planning, _ = convert_case(case, drop_unsupported_costs=drop)
    case_path = tmp_path / "case.json"
    case_path.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / "out"
    proc = subprocess.run(
        [str(gtopt_bin), str(case_path), "-d", str(out), "--solver", "highs"],
        capture_output=True,
        text=True,
        cwd=tmp_path,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    row = parse_solution_csv((out / "solution.csv").read_text(encoding="utf-8"))
    assert row.get("status") == "0", row
    ref = _expected(case, drop)
    assert float(row["obj_value"]) == pytest.approx(ref, rel=1e-6, abs=1e-6), key


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def test_cli_writes_the_planning(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "out"
    case = str(GILDA_OPTS / "demand_grid.json")
    assert main([case, "-o", str(out), "--drop-unsupported-costs"]) == 0
    captured = capsys.readouterr()
    written = out / "demand_grid.json"
    assert captured.out.strip() == str(written)
    assert "warning: grid 'g1': power_tariff" in captured.err
    assert _load(written)["system"]["name"] == "system test"


def test_cli_default_output_is_the_case_dir(tmp_path: Path) -> None:
    case = tmp_path / "home.json"
    case.write_text((CASES / "gilda_min.json").read_text(encoding="utf-8"))
    assert main([str(case)]) == 0
    # the planning replaces the gilda case of the same stem
    assert "system" in _load(case)


@pytest.mark.parametrize(
    ("name", "message"),
    [
        ("demand_grid.json", "power_tariff"),
        ("srts_grid.json", "'srtss'"),
        ("missing.json", "No such file"),
    ],
)
def test_cli_errors_return_2(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], name: str, message: str
) -> None:
    assert main([str(GILDA_OPTS / name), "-o", str(tmp_path)]) == 2
    assert message in capsys.readouterr().err
    assert not list(tmp_path.iterdir())


def test_cli_bad_json_returns_2(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    assert main([str(bad)]) == 2
    assert "gilda2gtopt:" in capsys.readouterr().err


def test_cli_check_options(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(["nothing.json", "--drop-unsupported-costs", "--check-options"])
    assert exc.value.code == 0
    doc = json.loads(capsys.readouterr().out)
    assert doc["options"]["drop_unsupported_costs"] is True
