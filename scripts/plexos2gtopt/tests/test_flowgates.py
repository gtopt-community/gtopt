# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS rows on line flows only -> native flowgates (:mod:`._flowgates`)."""

from __future__ import annotations

import dataclasses
import json
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt._flowgates import (
    classify_line_group,
    promote_flowgates,
    simplify_flowgates,
)
from plexos2gtopt.entities import (
    BundleSpec,
    FlowgateSpec,
    LineSpec,
    PlexosCase,
    UserConstraintSpec,
)
from plexos2gtopt.gtopt_writer import build_flowgate_array

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

# Rows of the CEN PCP week of 2026-05-25.
CHANGOS = (
    '1 * line("LosChangos500->Kimal500_I").flow'
    ' + 1 * line("LosChangos500->Kimal500_II").flow'
)
TOCOPILLA = (
    '1 * line("ElLoa220->Tocopilla220").flow'
    ' + 1 * line("Crucero220->Tocopilla220").flow <= 490'
)
TOCOPILLA_NEG = (
    '-1 * line("ElLoa220->Tocopilla220").flow'
    ' - 1 * line("Crucero220->Tocopilla220").flow <= 490'
)
RAHUE = (
    '1 * line("Prrahue220->Rahue220").flow'
    ' + 1 * line("Prropulli220->Rahue220").flow <= 183'
)
RAHUE_NEG = (
    '-1 * line("Prropulli220->Prrahue220").flow'
    ' - 1 * line("Prropulli220->Rahue220").flow <= 183'
)
JADRESIC = (
    '-1 * line("NvaZaldivar220->MonteMina220").flow'
    ' - 0.4 * line("Jadresic500->Jadresic220").flow <= 522'
)
SD_GOYO = (
    '0.45 * line("PAzucar220->DonGoyo220").flow'
    ' + 1 * line("PAzucar220->PuntaSierra220").flow <= 394'
)
SD_NAME = "SD_2026048051_PAzucar_PSierra_DGoyo"


def _uc(name: str, expr: str, **kw: Any) -> UserConstraintSpec:
    return UserConstraintSpec(name=name, expression=expr, **kw)


def _case(*ucs: UserConstraintSpec, skip: str = "") -> PlexosCase:
    """A case with every line that ``ucs`` name (except ``skip``)."""
    names = {
        part.split('"')[0] for uc in ucs for part in uc.expression.split('line("')[1:]
    }
    return PlexosCase(
        bundle=BundleSpec(),
        lines=tuple(
            LineSpec(object_id=i, name=n, bus_from="a", bus_to="b", tmax_ab=300.0)
            for i, n in enumerate(sorted(names - {skip}))
        ),
        user_constraints=ucs,
    )


def test_pair_with_changed_signs_is_one_flowgate() -> None:
    case, report = promote_flowgates(
        _case(
            _uc("Max_Tx_TocopillaKimal220_pos", TOCOPILLA),
            _uc("Max_Tx_TocopillaKimal220_neg", TOCOPILLA_NEG),
        )
    )
    assert not case.user_constraints
    (fg,) = case.flowgates
    assert fg.name == "Max_Tx_TocopillaKimal220"
    assert fg.coefficients == (1.0, 1.0)
    assert (fg.min_flow, fg.max_flow) == ((-490.0,), (490.0,))
    assert report[0]["user_constraints"] == [
        "Max_Tx_TocopillaKimal220_pos",
        "Max_Tx_TocopillaKimal220_neg",
    ]
    assert (report[0]["min_flow_mw"], report[0]["max_flow_mw"]) == (-490.0, 490.0)


def test_pair_with_two_senses_is_one_flowgate() -> None:
    case, _ = promote_flowgates(
        _case(
            _uc("CDC_I", CHANGOS + " <= 980", rhs_profile=(980.0,) * 24),
            _uc("CDC_II", CHANGOS + " >= -980", rhs_profile=(-980.0,) * 24),
        )
    )
    (fg,) = case.flowgates
    assert fg.name == "CDC"
    assert (fg.min_flow, fg.max_flow) == ((-980.0,), (980.0,))


def test_rows_on_other_lines_do_not_merge() -> None:
    """Rahue_Prropulli and its _neg row do not have the same lines."""
    case, _ = promote_flowgates(
        _case(_uc("Rahue_Prropulli", RAHUE), _uc("Rahue_Prropulli_neg", RAHUE_NEG))
    )
    first, second = case.flowgates
    assert (first.name, first.min_flow, first.max_flow) == (
        "Rahue_Prropulli",
        (),
        (183.0,),
    )
    assert (second.name, second.min_flow, second.max_flow) == (
        "Rahue_Prropulli_neg",
        (-183.0,),
        (),
    )


def test_negative_row_is_written_as_a_lower_limit() -> None:
    row = classify_line_group(_uc("Tx_Jadresic_I", JADRESIC))
    assert row is not None
    assert row.terms == (
        ("Jadresic500->Jadresic220", 0.4),
        ("NvaZaldivar220->MonteMina220", 1.0),
    )
    assert (row.lower, row.upper) == ((-522.0,), None)


def test_zero_sum_coefficients_have_one_direction() -> None:
    plus = classify_line_group(_uc("a", '1 * line("x").flow - 1 * line("y").flow <= 5'))
    minus = classify_line_group(
        _uc("b", '-1 * line("x").flow + 1 * line("y").flow <= 7')
    )
    assert plus is not None and minus is not None
    assert plus.terms == minus.terms
    assert (plus.upper, minus.lower) == ((5.0,), (-7.0,))


@pytest.mark.parametrize(
    "uc",
    [
        _uc("one", '1 * line("a").flow <= 5'),
        _uc("eq", CHANGOS + " = 5"),
        _uc("zero", '1 * line("a").flow + 0 * line("b").flow <= 5'),
        _uc("status", CHANGOS + ' + 3 * commitment("uc_g").status <= 5'),
        _uc("loss", '1 * line("a").loss + 1 * line("b").loss <= 5'),
        _uc("text", "nonsense"),
        _uc("soft", TOCOPILLA, penalty=10.0),
        _uc("free", TOCOPILLA, penalty_mode="soft"),
        _uc("off", TOCOPILLA, active=False),
        _uc("day", TOCOPILLA, daily_sum=True),
        _uc("stage", TOCOPILLA, scope="stage"),
        _uc("energy", TOCOPILLA, constraint_type="energy"),
    ],
    ids=lambda uc: uc.name,
)
def test_other_rows_stay(uc: UserConstraintSpec) -> None:
    case = _case(uc)
    new, report = promote_flowgates(case)
    assert new is case
    assert not report


def test_unknown_line_and_other_family_stay() -> None:
    case = _case(_uc("r", RAHUE), skip="Prrahue220->Rahue220")
    assert promote_flowgates(case)[0] is case
    case = _case(_uc("r", RAHUE, family="reserve"))
    assert promote_flowgates(case)[0] is case


@pytest.mark.parametrize(
    "options",
    [
        {"mode": "uc"},
        {"uc_mode": "soft"},
        {"uc_mode": "off"},
        {"default_penalty": 100.0},
        {"off": frozenset({"operational"})},
        {"only": frozenset({"security"})},
    ],
)
def test_options_that_keep_the_rows(options: dict[str, Any]) -> None:
    case = _case(_uc("r", RAHUE))
    assert promote_flowgates(case, **options) == (case, [])


def test_bad_mode() -> None:
    with pytest.raises(ValueError, match="line-group-limits"):
        promote_flowgates(_case(), mode="x")


@pytest.mark.parametrize(
    ("scheduled", "sd_limits", "mode", "replaced"),
    [
        (True, "keep", "report", True),
        (True, "keep-cuts", "preventive", True),
        (True, "replace", "off", False),
        (False, "keep", "report", True),
        (False, "keep-cuts", "preventive", False),
        (False, None, "preventive", False),
    ],
)
def test_security_rows(
    scheduled: bool, sd_limits: str | None, mode: str, replaced: bool
) -> None:
    """An always-on LODF row may become a native contingency: it waits."""
    profile = (100000.0,) * 8 + (394.0,) * 11 + (100000.0,) * 5 if scheduled else ()
    case, _ = promote_flowgates(
        _case(_uc(SD_NAME, SD_GOYO, rhs_profile=profile)),
        contingency_mode=mode,
        sd_limits=sd_limits,
    )
    assert bool(case.flowgates) is replaced
    assert bool(case.user_constraints) is not replaced


def test_security_row_on_three_lines_is_a_corridor() -> None:
    """Two monitored lines: never a native contingency."""
    expr = '1 * line("a").flow + 1 * line("b").flow + 0.16 * line("c").flow <= 394'
    case, _ = promote_flowgates(
        _case(_uc("SD_2026048051_LCebada", expr)),
        contingency_mode="preventive",
        sd_limits="keep-cuts",
    )
    assert len(case.flowgates) == 1


def test_same_side_rows_take_the_tightest_hour() -> None:
    case, _ = promote_flowgates(
        _case(
            _uc("a", RAHUE),
            _uc("b", RAHUE, rhs_profile=(100.0, 200.0)),
            _uc("c", RAHUE, rhs_profile=(1.0, 2.0, 3.0)),
        )
    )
    (fg,) = case.flowgates
    assert (fg.name, fg.max_flow) == ("a", (100.0, 183.0))
    # Another number of hours cannot be merged: the row stays.
    assert [uc.name for uc in case.user_constraints] == ["c"]


def test_names_stay_unique() -> None:
    case = _case(_uc("X_pos", TOCOPILLA), _uc("X_neg", TOCOPILLA_NEG), _uc("X", RAHUE))
    names = [f.name for f in promote_flowgates(case)[0].flowgates]
    assert names == ["X", "X_2"]


def test_writer_fields() -> None:
    out = build_flowgate_array(
        (
            FlowgateSpec("a", ("l1", "l2"), (1.0, 1.0), (-5.0,), (5.0,), "PLEXOS a"),
            FlowgateSpec("b", ("l1", "l2"), (1.0, -1.0), (), (4.0, 8.0, 6.0)),
        ),
        block_layout=((1, 2), (3,)),
    )
    assert out[0] == {
        "uid": 1,
        "name": "a",
        "description": "PLEXOS a",
        "lines": ["l1", "l2"],
        "min_flow": -5.0,
        "max_flow": 5.0,
    }
    assert out[1]["coefficients"] == [1.0, -1.0]
    assert len(out[1]["max_flow"][0]) == 2
    assert "min_flow" not in out[1]


def _system(**limits: Any) -> dict[str, Any]:
    line = {"bus_a": "a", "bus_b": "b", "tmax_ab": 300, "tmax_ba": 200}
    return {
        "line_array": [
            {"uid": 1, "name": "l1", **line},
            {"uid": 2, "name": "l2", **line},
        ],
        "flowgate_array": [{"uid": 1, "name": "f", "lines": ["l1", "l2"], **limits}],
    }


def test_open_hours_come_down_to_the_ratings() -> None:
    system = _system(
        max_flow=[[100000.0, 394.0]], min_flow=[[-100000.0, -50.0]], coefficients=[1, 1]
    )
    report = simplify_flowgates(system)
    fg = system["flowgate_array"][0]
    assert fg["max_flow"] == [[pytest.approx(660.0), 394.0]]
    assert fg["min_flow"] == [[pytest.approx(-440.0), -50.0]]
    assert report == {
        "never_binding": [],
        "open_hours": [
            {"name": "f", "limit": "max_flow"},
            {"name": "f", "limit": "min_flow"},
        ],
    }


def test_limits_that_never_bind_go() -> None:
    assert simplify_flowgates({}) == {"never_binding": [], "open_hours": []}
    # Largest flows: 600 MW forward, 400 MW backward.
    system = _system(max_flow=600.0, min_flow=-399.0)
    report = simplify_flowgates(system)
    (fg,) = system["flowgate_array"]
    assert "max_flow" not in fg
    assert fg["min_flow"] == -399.0
    assert report["never_binding"] == [{"name": "f", "limit": "max_flow"}]
    system = _system(max_flow=100000.0, min_flow=-3000.0)
    assert len(simplify_flowgates(system)["never_binding"]) == 2
    assert "flowgate_array" not in system


def test_line_without_known_rating_keeps_the_limit() -> None:
    system = _system(max_flow=[[100000.0, 5.0]])
    system["flowgate_array"][0]["lines"] = ["l1", "zz"]
    assert not simplify_flowgates(system)["open_hours"]
    assert system["flowgate_array"][0]["max_flow"] == [[100000.0, 5.0]]


@pytest.mark.parametrize("mode", ["flowgate", "uc"])
def test_conversion_end_to_end(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    """The option reaches the written case and the provenance file."""
    original = p2g.extract_case

    def with_row(*args: Any, **kwargs: Any) -> PlexosCase:
        case = original(*args, **kwargs)
        end = case.nodes[0].name
        other = dataclasses.replace(case.nodes[0], object_id=9000, name="other")
        lines = tuple(
            LineSpec(9001 + i, name, end, "other", tmax_ab=100.0, tmin_ab=-100.0)
            for i, name in enumerate(("c1", "c2"))
        )
        expr = '1 * line("c1").flow + 1 * line("c2").flow'
        return dataclasses.replace(
            case,
            nodes=(*case.nodes, other),
            lines=(*case.lines, *lines),
            user_constraints=(
                *case.user_constraints,
                _uc("Corr_pos", expr + " <= 40"),
                _uc("Corr_neg", expr + " >= -30"),
            ),
        )

    monkeypatch.setattr(p2g, "extract_case", with_row)
    p2g.convert_plexos_bundle(
        {
            "input_bundle": _BUNDLE,
            "output_dir": tmp_path,
            "output_file": tmp_path / "case.json",
            "horizon_mode": "hourly",
            "horizon_days": 1,
            "lp_relax": True,
            "run_check": False,
            "line_group_limits": mode,
            "uc_emit": "inline",
        }
    )
    (provenance,) = tmp_path.glob("*.provenance.json")
    planning = json.loads((tmp_path / "case.json").read_text(encoding="utf-8"))
    system = planning["system"]
    rows = {uc["name"] for uc in system.get("user_constraint_array", [])}
    listed = json.loads(provenance.read_text(encoding="utf-8"))[
        "native_user_constraints"
    ]["line_groups_to_flowgates"]
    if mode == "uc":
        assert {"Corr_pos", "Corr_neg"} <= rows
        assert not system.get("flowgate_array")
        assert not listed
        return
    (fg,) = system["flowgate_array"]
    assert (fg["name"], fg["min_flow"], fg["max_flow"]) == ("Corr", -30.0, 40.0)
    assert not {"Corr_pos", "Corr_neg"} & rows
    assert listed[0]["user_constraints"] == ["Corr_pos", "Corr_neg"]
