# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.solution_csv (physical objective resolution)."""

from __future__ import annotations

import json

import pytest

from gtopt_shared.solution_csv import (
    method_of,
    planning_method,
    total_objective,
    CONVENTION_COLUMN,
    CONVENTION_LEGACY_RAW,
    CONVENTION_PHYSICAL,
    ScaleObjectiveMismatchError,
    default_scale_objective,
    format_gtopt_build,
    parse_solution_csv,
    resolve_objective,
)

_CURRENT = (
    "scene,phase,status,status_name,obj_value,kappa,max_kappa,gap,gap_change,"
    "solve_ticks,solve_time_s,solve_calls,infeasible_count,scale_objective\n"
    "0,0,0,optimal,23163.42,284,284,0,1,0.01,0.002,1,0,1000\n"
    "0,1,0,optimal,99.0,284,284,0,1,0.01,0.002,1,0,1000\n"
)


def test_parse_current_layout_returns_first_row():
    row = parse_solution_csv(_CURRENT)
    assert row["obj_value"] == "23163.42"
    assert row["phase"] == "0"
    assert row["scale_objective"] == "1000"


def test_parse_legacy_key_value_layout():
    row = parse_solution_csv("obj_value,3.0\nstatus,0\n")
    assert row == {"obj_value": "3.0", "status": "0"}


def test_parse_empty_and_header_only():
    assert not parse_solution_csv("")
    assert not parse_solution_csv("scene,phase,status,obj_value\n")


def test_current_layout_is_physical_and_never_rescaled():
    obj = resolve_objective(parse_solution_csv(_CURRENT))
    assert obj is not None
    assert obj.value == pytest.approx(23163.42)
    assert obj.raw == pytest.approx(23.16342)
    assert obj.scale_objective == pytest.approx(1000.0)
    assert obj.convention == CONVENTION_COLUMN
    # The fallback is ignored when the column is present.
    obj2 = resolve_objective(parse_solution_csv(_CURRENT), fallback_scale=7.0)
    assert obj2 is not None and obj2.value == pytest.approx(23163.42)


def test_override_validates_against_column():
    row = parse_solution_csv(_CURRENT)
    obj = resolve_objective(row, scale_objective=1000.0)
    assert obj is not None and obj.value == pytest.approx(23163.42)
    with pytest.raises(ScaleObjectiveMismatchError, match="1000"):
        resolve_objective(row, scale_objective=1.0)


def test_physical_era_without_column():
    row = {"obj_value": "5000", "solve_ticks": "0.1"}
    obj = resolve_objective(row, fallback_scale=1000.0)
    assert obj is not None
    assert obj.value == pytest.approx(5000.0)
    assert obj.raw == pytest.approx(5.0)
    assert obj.convention == CONVENTION_PHYSICAL
    unknown = resolve_objective(row)
    assert unknown is not None
    assert unknown.raw is None and unknown.scale_objective is None


def test_legacy_layout_is_lp_raw():
    row = {"obj_value": "23.16342", "kappa": "1"}
    obj = resolve_objective(row, scale_objective=1000.0)
    assert obj is not None
    assert obj.value == pytest.approx(23163.42)
    assert obj.raw == pytest.approx(23.16342)
    assert obj.convention == CONVENTION_LEGACY_RAW
    # Default factor: the monolithic default.
    default = resolve_objective(row)
    assert default is not None and default.value == pytest.approx(23163.42)
    # A file known to be physical can be read with scale_objective=1.
    as_is = resolve_objective(row, scale_objective=1.0)
    assert as_is is not None and as_is.value == pytest.approx(23.16342)


@pytest.mark.parametrize("value", [None, "", "nan", "abc"])
def test_missing_or_bad_obj_value(value):
    row = {} if value is None else {"obj_value": value}
    assert resolve_objective(row) is None


@pytest.mark.parametrize(
    ("options", "expected"),
    [
        (None, None),
        ({}, 1000.0),
        ({"method": "sddp"}, 1000.0),
        ({"method": "cascade"}, 1000.0),
        ({"method": "sddp", "model_options": {"scale_objective": 10}}, 10.0),
        ({"scale_objective": 500}, 500.0),
    ],
)
def test_default_scale_objective(options, expected):
    assert default_scale_objective(options) == expected


@pytest.mark.parametrize(
    ("version", "revision", "expected"),
    [
        ("1.1.0", "v1.1.0", "1.1.0"),
        ("1.1.0", "v1.1.0-20-g5a4fd2ef8", "1.1.0 (v1.1.0-20-g5a4fd2ef8)"),
        ("1.1.0", "v1.1.0-dirty", "1.1.0 (v1.1.0-dirty)"),
        ("1.1.0", "unknown", "1.1.0"),
        ("1.1.0", "", "1.1.0"),
        ("1.1.0", None, "1.1.0"),
        ("1.2.0-dev", "v1.1.0-23-gabc", "1.2.0-dev (v1.1.0-23-gabc)"),
        (None, "v1.1.0", None),
        ("", "v1.1.0", None),
    ],
)
def test_format_gtopt_build(version, revision, expected):
    assert format_gtopt_build(version, revision) == expected


def test_parse_keeps_build_columns():
    text = (
        "scene,phase,status,obj_value,scale_objective,gtopt_version,gtopt_revision\n"
        "0,0,0,1.5,1,1.1.0,v1.1.0-3-gdeadbeef\n"
    )
    row = parse_solution_csv(text)
    assert row["gtopt_version"] == "1.1.0"
    assert row["gtopt_revision"] == "v1.1.0-3-gdeadbeef"


_NO_KAPPA = (
    "scene,phase,status,status_name,obj_value,gap,gap_change,"
    "solve_ticks,solve_time_s,solve_calls,infeasible_count,scale_objective\n"
    "0,0,0,optimal,23163.42,0,1,0.01,0.002,1,0,1000\n"
)


def test_parse_layout_without_kappa_columns():
    """kappa_mode=off drops kappa/max_kappa; the rest parses by name."""
    row = parse_solution_csv(_NO_KAPPA)
    assert "kappa" not in row
    assert "max_kappa" not in row
    assert row["obj_value"] == "23163.42"
    assert row["gap"] == "0"
    assert row["scale_objective"] == "1000"
    obj = resolve_objective(row)
    assert obj is not None
    assert obj.value == pytest.approx(23163.42)


# scenes 1, 2 x phases 1, 2: 10 and 30 are the totals of the scenes in an
# SDDP run (4 and 5 are the future cost already inside them)
_CELLS = (
    "scene,phase,status,obj_value,solve_ticks,scale_objective\n"
    "1,1,0,10,1,1000\n1,2,0,4,1,1000\n2,1,0,30,1,1000\n2,2,0,5,1,1000\n"
)


@pytest.mark.parametrize(
    ("method", "expected"),
    [("sddp", 40.0), ("cascade", 40.0), (None, 40.0), ("monolithic", 49.0)],
)
def test_total_objective_of_scenes_and_phases(tmp_path, method, expected):
    """[regresión] The first row (10) was reported as the cost of the run."""
    if method is not None:
        (tmp_path / "planning.json").write_text(
            json.dumps({"options": {"method": method}}), encoding="utf-8"
        )
    row = parse_solution_csv(_CELLS, planning_method(tmp_path))
    obj = resolve_objective(row)
    assert obj is not None
    assert obj.value == pytest.approx(expected)
    assert obj.raw == pytest.approx(expected / 1000.0)
    assert (row["scene"], row["phase"]) == ("1", "1")


def test_total_objective_without_a_cell_value():
    """An infeasible (nan) or withheld (empty) cell leaves no total."""
    for bad in ("nan", ""):
        row = parse_solution_csv(_CELLS.replace("30", bad), "sddp")
        assert row["obj_value"] == ""
        assert resolve_objective(row) is None
    assert total_objective([]) is None


def test_method_of():
    assert method_of(None) is None
    assert method_of({"simulation": {}}) is None
    assert method_of({"options": {}}) == "monolithic"
    assert method_of({"options": {"method": "cascade"}}) == "cascade"


def _bounded(*rows: str) -> str:
    header = (
        "scene,phase,status,obj_value,best_bound,bound_gap_abs,bound_gap,"
        "bound_kind,relaxed_tolerance"
    )
    return "\n".join([header, *rows]) + "\n"


def test_bound_columns_of_one_cell_are_kept():
    row = parse_solution_csv(_bounded("0,0,0,100.0,99.0,1.0,0.01,exact,0"))
    assert row["best_bound"] == "99.0"
    assert row["bound_kind"] == "exact"


def test_bound_columns_add_up_like_the_objective():
    row = parse_solution_csv(
        _bounded(
            "0,0,0,100.0,99.0,1.0,0.01,exact,0",
            "1,0,0,300.0,297.0,3.0,0.01,approximate,1",
        )
    )
    assert float(row["obj_value"]) == 400.0
    assert float(row["best_bound"]) == 396.0
    assert float(row["bound_gap_abs"]) == 4.0
    assert float(row["bound_gap"]) == pytest.approx(0.01)
    assert row["bound_kind"] == "approximate"
    assert row["relaxed_tolerance"] == "1"


def test_bound_columns_are_empty_when_a_cell_has_no_bound():
    row = parse_solution_csv(
        _bounded("0,0,0,100.0,99.0,1.0,0.01,exact,0", "1,0,0,300.0,,,,,")
    )
    assert float(row["obj_value"]) == 400.0
    for name in ("best_bound", "bound_gap_abs", "bound_gap", "bound_kind"):
        assert row[name] == ""
    assert row["relaxed_tolerance"] == ""


def test_total_bound_with_a_zero_objective():
    row = parse_solution_csv(
        _bounded("0,0,0,5.0,4.0,1.0,0.2,exact,0", "1,0,0,-5.0,-5.0,0,0,exact,0")
    )
    assert float(row["bound_gap_abs"]) == 1.0
    assert row["bound_gap"] == ""
    assert row["bound_kind"] == "exact"
    assert row["relaxed_tolerance"] == "0"


def test_old_files_get_no_bound_columns():
    assert "best_bound" not in parse_solution_csv(_CURRENT)
