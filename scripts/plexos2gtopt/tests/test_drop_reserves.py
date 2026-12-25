# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserves off``: a reserve-free case for diagnostic solves.

The switch removes the reserve / inertia zones and provisions and the
battery reserve fields, strips the reserve terms of every user
constraint (provisions fixed at 0) and drops the rows left with no
element term.  ``--reserves keep`` (default) leaves the planning as is.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._drop_reserves import (
    RESERVE_ARRAYS,
    drop_reserves,
    strip_reserve_terms,
)
from plexos2gtopt._empty_uc import constant_operands
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

_RES_REFS = (
    "reserve_provision(",
    "inertia_provision(",
    "reserve_zone(",
    "inertia_zone(",
)


# --------------------------------------------------------------------------
# term stripping
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("expr", "expected", "removed"),
    [
        (
            '1 * generator("G").generation + 1 * reserve_provision("p").up <= 250',
            '1 * generator("G").generation <= 250',
            1,
        ),
        (
            '-3.73 * generator("A").generation - 1e-05 * reserve_provision("p").up'
            ' - 2 * generator("B").generation >= -5',
            '-3.73 * generator("A").generation - 2 * generator("B").generation >= -5',
            1,
        ),
        (
            # leading unary minus on a reserve term; DV term survives
            '- 0.03 * reserve_provision("a").up - 0.02 * reserve_provision("b").up'
            ' + 1 * decision_variable("STORE_DV").value = 0',
            '1 * decision_variable("STORE_DV").value = 0',
            2,
        ),
        (
            # names with '-', '>' and '(-)' never split a term
            '-1 * line("N500->N220").flow + 1 * reserve_provision("x (-)").up <= 10',
            '-1 * line("N500->N220").flow <= 10',
            1,
        ),
        (
            '1 * reserve_provision("a").up + 2 * inertia_provision("i").value >= 30',
            "0 >= 30",
            2,
        ),
        (
            # ranged row: both bounds kept
            '10 <= 1 * generator("g").generation - 1 * reserve_zone("z").up <= 20',
            '10 <= 1 * generator("g").generation <= 20',
            1,
        ),
        (
            # a second term starting with '-' after the removed one
            '1 * reserve_provision("a").up - 2 * generator("g").generation <= 0',
            '-2 * generator("g").generation <= 0',
            1,
        ),
    ],
)
def test_strip_reserve_terms(expr: str, expected: str, removed: int) -> None:
    new, n = strip_reserve_terms(expr)
    assert new == expected
    assert n == removed


def test_strip_without_reserve_terms_is_identity() -> None:
    expr = '1 * generator("G").generation + 2 * line("A->B").flow <= 3'
    assert strip_reserve_terms(expr) == (expr, 0)


def test_reserve_name_inside_quotes_is_not_a_reference() -> None:
    # an element NAMED like a reference is not a reserve term
    expr = '1 * generator("reserve_provision(x)").generation <= 3'
    new, n = strip_reserve_terms(expr)
    assert n == 0
    assert new == expr


# --------------------------------------------------------------------------
# planning-level pass
# --------------------------------------------------------------------------


def _planning() -> dict[str, Any]:
    return {
        "system": {
            "reserve_zone_array": [{"uid": 1, "name": "Z"}],
            "reserve_provision_array": [{"uid": 1, "name": "p", "generator": "G"}],
            "inertia_zone_array": [{"uid": 1, "name": "I"}],
            "inertia_provision_array": [{"uid": 1, "name": "i", "generator": "G"}],
            "battery_array": [
                {"uid": 1, "name": "B", "reserve_sustain_hours": 1.0, "emax": 4},
                {"uid": 2, "name": "C", "emax": 2},
            ],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "HEADROOM",
                    "expression": '1 * generator("G").generation'
                    ' + 1 * reserve_provision("p").up <= 100',
                },
                {
                    "uid": 2,
                    "name": "REQ",
                    "expression": '1 * reserve_provision("p").up >= 30',
                },
                {
                    "uid": 3,
                    "name": "PLAIN",
                    "expression": '1 * generator("G").generation <= 90',
                },
            ],
        }
    }


def test_drop_reserves_planning() -> None:
    planning = _planning()
    report = drop_reserves(planning)
    sys_d = planning["system"]
    for key in RESERVE_ARRAYS:
        assert key not in sys_d
    assert report.elements == dict.fromkeys(RESERVE_ARRAYS, 1)
    assert "reserve_sustain_hours" not in sys_d["battery_array"][0]
    assert sys_d["battery_array"][0]["emax"] == 4
    assert report.battery_fields == 1
    ucs = {uc["name"]: uc for uc in sys_d["user_constraint_array"]}
    assert set(ucs) == {"HEADROOM", "PLAIN"}
    assert ucs["HEADROOM"]["expression"] == '1 * generator("G").generation <= 100'
    assert ucs["HEADROOM"]["uid"] == 1
    assert ucs["PLAIN"]["expression"] == '1 * generator("G").generation <= 90'
    assert report.dropped_constraints == ["REQ"]
    assert report.rewritten_constraints == ["HEADROOM"]
    assert report.stripped_terms == 2
    prov = report.as_dict()
    assert prov["mode"] == "off"
    assert prov["dropped_constraints"] == ["REQ"]
    assert prov["rewritten_constraints"] == 1


def _dv(name: str) -> dict[str, Any]:
    return {"name": name, "lower_bound": 0.0}


def test_drop_reserves_propagates_through_requirement_variables(
    caplog: pytest.LogCaptureFixture,
) -> None:
    # REQ_A / REQ_B are defined as sums of provisions; a third row needs
    # them >= 5 (a "max share of one unit" row).  With every provision at
    # 0 they are 0 too: the row cannot hold and must go, not be emitted
    # as an infeasible ``-REQ_A - REQ_B <= -5``.
    planning: dict[str, Any] = {
        "system": {
            "reserve_provision_array": [{"uid": 1, "name": "p"}],
            "decision_variable_array": [_dv("REQ_A"), _dv("REQ_B"), _dv("OTHER")],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "DEF_A",
                    "expression": '-1 * decision_variable("REQ_A").value'
                    ' + 1 * reserve_provision("p").up = 0',
                },
                {
                    "uid": 2,
                    "name": "DEF_B",
                    "expression": '1 * reserve_provision("p").dn'
                    ' - 1 * decision_variable("REQ_B").value = 0',
                },
                {
                    "uid": 3,
                    "name": "SHARE",
                    "expression": '1 * reserve_provision("p").up'
                    ' - 1 * decision_variable("REQ_A").value'
                    ' - 1 * decision_variable("REQ_B").value <= -5',
                },
                {
                    "uid": 4,
                    "name": "USES_A",
                    "expression": '1 * generator("G").generation'
                    ' + 2 * decision_variable("REQ_A").value <= 100',
                },
                {
                    "uid": 5,
                    "name": "KEEP_DV",
                    "expression": '1 * decision_variable("OTHER").value'
                    ' + 1 * generator("G").generation <= 7',
                },
            ],
        }
    }
    with caplog.at_level(logging.INFO):
        report = drop_reserves(planning)
    sys_d = planning["system"]
    ucs = {uc["name"]: uc["expression"] for uc in sys_d["user_constraint_array"]}
    assert set(ucs) == {"USES_A", "KEEP_DV"}
    assert ucs["USES_A"] == '1 * generator("G").generation <= 100'
    assert ucs["KEEP_DV"].startswith('1 * decision_variable("OTHER")')
    assert [d["name"] for d in sys_d["decision_variable_array"]] == ["OTHER"]
    assert report.zeroed_decision_variables == ["REQ_A", "REQ_B"]
    assert set(report.dropped_constraints) == {"DEF_A", "DEF_B", "SHARE"}
    assert report.infeasible_dropped == ["SHARE"]
    warnings = [r.getMessage() for r in caplog.records if r.levelno == logging.WARNING]
    assert any("SHARE" in m and "cannot hold" in m for m in warnings)
    for expr in ucs.values():
        assert "REQ_" not in expr


def test_pinned_dv_requires_zero_rhs_equality() -> None:
    # a DV bounded (not pinned) by its row is not propagated
    planning: dict[str, Any] = {
        "system": {
            "reserve_provision_array": [{"uid": 1, "name": "p"}],
            "decision_variable_array": [_dv("D")],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "BOUND",
                    "expression": '1 * decision_variable("D").value'
                    ' - 1 * reserve_provision("p").up <= 0',
                },
                {
                    "uid": 2,
                    "name": "USE",
                    "expression": '1 * decision_variable("D").value'
                    ' + 1 * generator("G").generation <= 9',
                },
            ],
        }
    }
    report = drop_reserves(planning)
    assert not report.zeroed_decision_variables
    names = {uc["name"] for uc in planning["system"]["user_constraint_array"]}
    assert names == {"BOUND", "USE"}


def test_drop_reserves_empty_planning_is_noop(
    caplog: pytest.LogCaptureFixture,
) -> None:
    planning: dict[str, Any] = {"system": {"bus_array": [{"uid": 1}]}}
    with caplog.at_level(logging.WARNING):
        report = drop_reserves(planning)
    assert planning == {"system": {"bus_array": [{"uid": 1}]}}
    assert not report.elements
    assert not report.dropped_constraints
    assert any("no elements" in r.getMessage() for r in caplog.records)


def test_cli_flag_default_keep() -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).reserves == "keep"
    assert parser.parse_args(["-i", "x", "--reserves", "off"]).reserves == "off"
    with pytest.raises(SystemExit):
        parser.parse_args(["-i", "x", "--reserves", "soft"])


# --------------------------------------------------------------------------
# end to end on the synthetic native_reserve fixture
# --------------------------------------------------------------------------


def _convert(tmp_path: Path, reserves: str | None) -> tuple[dict[str, Any], Path]:
    out_dir = tmp_path / f"out_{reserves}"
    out_file = out_dir / "native_reserve.json"
    options: dict[str, Any] = {
        "input_bundle": _BUNDLE,
        "output_dir": out_dir,
        "output_file": out_file,
        "horizon_mode": "hourly",
        "horizon_days": 1,
        "lp_relax": True,
        "run_check": False,
    }
    if reserves is not None:
        options["reserves"] = reserves
    # Keeps constraints that read a reserve zone (the cost link rows).
    options["reserve_requirement_cost"] = "plexos"
    convert_plexos_bundle(options)
    return json.loads(out_file.read_text()), out_file


def _all_uc_text(planning: dict[str, Any], out_file: Path) -> str:
    inline = json.dumps(planning["system"].get("user_constraint_array", []))
    pampl = "\n".join(p.read_text() for p in sorted(out_file.parent.glob("uc_*.pampl")))
    return inline + "\n" + pampl


def test_e2e_reserves_off(tmp_path: Path) -> None:
    keep, keep_file = _convert(tmp_path, None)
    off, off_file = _convert(tmp_path, "off")
    # default keeps the reserve model of the fixture
    assert keep["system"].get("reserve_zone_array")
    assert keep["system"].get("reserve_provision_array")
    assert any(ref in _all_uc_text(keep, keep_file) for ref in _RES_REFS)
    # off: no reserve element nor reference reaches gtopt
    for key in RESERVE_ARRAYS:
        assert key not in off["system"]
    text = _all_uc_text(off, off_file)
    for ref in _RES_REFS:
        assert ref not in text
    for bat in off["system"].get("battery_array", []):
        assert not [k for k in bat if k.startswith("reserve_")]
    for uc in off["system"].get("user_constraint_array", []):
        assert constant_operands(uc["expression"]) is None, uc["name"]
    prov = json.loads(off_file.with_suffix(".provenance.json").read_text())
    assert prov["reserves"]["mode"] == "off"
    assert prov["reserves"]["stripped_terms"] > 0
    assert prov["reserves"]["dropped_constraints"]
    keep_prov = json.loads(keep_file.with_suffix(".provenance.json").read_text())
    assert "reserves" not in keep_prov
    # the non-reserve model is untouched
    for key in ("bus_array", "generator_array", "line_array", "demand_array"):
        assert off["system"].get(key) == keep["system"].get(key)
