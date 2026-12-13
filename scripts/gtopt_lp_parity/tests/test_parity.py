# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the per-class statistics and of ``compare``."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_lp_parity import (
    GTOPT,
    PLP,
    ClassParity,
    ClassStats,
    ParityReport,
    classify_model,
    compare,
    compare_models,
    parse_lp_text,
)

from .conftest import GTOPT_LP, PLP_LP


@pytest.fixture(name="report")
def report_fixture(plp_lp: Path, gtopt_lp: Path) -> ParityReport:
    return compare(plp_lp, gtopt_lp)


def _get(report: ParityReport, kind: str, name: str) -> ClassParity:
    cls = report.get(kind, name)
    assert cls is not None, f"{kind} class {name} missing"
    return cls


def test_summary(report: ParityReport, plp_lp: Path) -> None:
    assert report.plp.path == str(plp_lp)
    assert report.plp.name == "LP_3_1"
    assert (report.plp.dialect, report.gtopt.dialect) == (PLP, GTOPT)
    assert (report.plp.columns, report.plp.rows) == (27, 17)
    assert report.plp.nnz == 48
    assert report.plp.unclassified_columns == {"zzN": 1}
    assert report.plp.unclassified_rows == {"gN_N zzN": 1}
    assert report.plp.n_unclassified_columns == 1
    assert report.plp.n_unclassified_rows == 1
    assert report.plp.classified_columns_pct == pytest.approx(100 * 26 / 27)
    assert report.plp.classified_rows_pct == pytest.approx(100 * 16 / 17)
    assert report.gtopt.unclassified_columns == {}
    assert report.gtopt.unclassified_rows == {}
    assert report.gtopt.integrality() == {}


def test_column_classes(report: ParityReport) -> None:
    gen = _get(report, "column", "generation")
    assert gen.plp is not None and gen.gtopt is not None
    assert (gen.plp.count, gen.gtopt.count) == (3, 3)
    assert (gen.plp.elements, gen.plp.fixed, gen.plp.fixed_zero) == (3, 1, 1)
    assert (gen.plp.boxed, gen.plp.active) == (2, 2)
    assert (gen.plp.obj_nonzero, gen.plp.obj_min, gen.plp.obj_max) == (2, 10.0, 500.0)
    assert gen.plp.nnz == 6  # c1 (g1, g3), c2, c12, c13, c17
    assert gen.gtopt.nnz == 7
    assert gen.diff() == {
        "count": 0,
        "elements": 0,
        "active": 1,
        "nnz": 1,
        "fixed": -1,
        "fixed_zero": -1,
        "free": 0,
        "boxed": 1,
        "lower_only": 0,
        "upper_only": 0,
        "obj_nonzero": -1,
    }
    assert gen.range_diffs() == ["obj"]
    assert gen.status == "differs"
    assert gen.note

    angle = _get(report, "column", "bus_angle")
    assert angle.plp is not None and angle.gtopt is not None
    assert (angle.plp.free, angle.plp.fixed_zero) == (1, 1)
    assert (angle.gtopt.boxed, angle.gtopt.fixed_zero) == (1, 1)
    # same count, elements, active and nonzeros, but free vs boxed
    assert {k: v for k, v in angle.diff().items() if v} == {"free": -1, "boxed": 1}
    assert angle.status == "differs"

    stage = _get(report, "column", "battery_stage")
    assert not any(stage.diff().values())
    assert stage.status == "match"
    assert not stage.range_diffs()

    volume = _get(report, "column", "reservoir_volume")
    assert volume.plp is not None and volume.gtopt is not None
    assert (volume.plp.count, volume.plp.elements) == (2, 1)  # ve1 and vf1
    assert (volume.gtopt.count, volume.gtopt.fixed) == (2, 1)

    irrigation = _get(report, "column", "irrigation")
    assert irrigation.plp is not None
    assert irrigation.plp.count == 4  # qx1@1_1, m_vmgorf, m_qri1, l_qdr_1
    # index 1 three times, and the index-less m_vmgorf is its own element
    assert irrigation.plp.elements == 2
    assert not irrigation.range_diffs()
    assert irrigation.status == "plp_only"
    assert irrigation.diff() == {}

    spill = _get(report, "column", "reservoir_spill")
    assert spill.plp is not None and spill.gtopt is not None
    assert spill.plp.lower_only == 1  # default bounds [0, +inf)
    assert (spill.plp.coef_min, spill.plp.coef_max) == (1.0, 1.0)

    load = _get(report, "column", "load")
    assert load.status == "gtopt_only"
    assert load.gtopt is not None and load.gtopt.obj_max == pytest.approx(0.5)
    assert load.side(PLP) is None and load.side(GTOPT) is load.gtopt

    unknown = report.get("column", "?")
    assert unknown is None  # unclassified names are listed, not a class


def test_upper_only_bound() -> None:
    stats = ClassStats()
    stats.add_column(float("-inf"), 4.0, 0.0, "1")
    assert (stats.upper_only, stats.obj_nonzero, stats.obj_min) == (1, 0, None)


def test_row_classes(report: ParityReport) -> None:
    expected = {
        "bus_balance": (2, 2),
        "kirchhoff": (1, 1),
        "turbine_conversion": (None, 1),
        "hydro_balance": (1, 1),
        "reservoir_balance": (2, 1),
        "reservoir_spill_volume": (2, None),
        "reservoir_soft_min": (1, 1),
        "filtration": (1, 1),
        "battery_energy_balance": (1, 1),
        "battery_stage_close": (1, 1),
        "battery_discharge_link": (1, 1),
        "battery_charge_link": (1, 2),
        "optimality_cut": (1, 1),
        "feasibility_cut": (None, 1),
        "irrigation": (1, None),
        "user_constraint": (None, 1),
        "reservezone_urequirement": (None, 1),
    }
    found = {
        cls.name: (
            cls.plp.count if cls.plp else None,
            cls.gtopt.count if cls.gtopt else None,
        )
        for cls in report.of_kind("row")
    }
    assert found == expected
    # table order first, then the classes without a table entry
    assert list(found)[:2] == ["bus_balance", "kirchhoff"]
    assert list(found)[-1] == "reservezone_urequirement"

    balance = _get(report, "row", "bus_balance")
    assert balance.plp is not None and balance.gtopt is not None
    assert (balance.plp.equal, balance.plp.less, balance.plp.greater) == (2, 0, 0)
    assert (balance.plp.rhs_nonzero, balance.plp.rhs_max) == (1, 40.0)
    assert (balance.gtopt.rhs_nonzero, balance.gtopt.rhs_min) == (0, None)
    assert balance.plp.nnz == 8
    assert (balance.plp.coef_min, balance.plp.coef_max) == (0.5, 1.01)
    assert balance.diff()["nnz"] == -1
    assert balance.diff()["rhs_nonzero"] == -1
    assert balance.status == "differs"
    assert balance.range_diffs() == ["coef", "rhs"]
    soft = _get(report, "row", "reservoir_soft_min")
    # same count and nonzeros, both >= here; a sense change alone is a difference
    assert soft.status == "match"
    assert soft.plp is not None
    soft.plp.greater, soft.plp.less = 0, 1
    assert {k: v for k, v in soft.diff().items() if v} == {"less": -1, "greater": 1}
    assert soft.status == "differs"
    cut = _get(report, "row", "optimality_cut")
    assert cut.plp is not None and cut.plp.greater == 1
    assert _get(report, "row", "reservoir_spill_volume").plp is not None
    assert {cls.name for cls in report.unmapped()} >= {"turbine_conversion", "load"}


def test_empty_rows_and_gtopt_fallback_to_signature() -> None:
    # CPLEX writes a row without columns as "c1: = 0"; c3 has a zero coefficient
    plp = (
        "Minimize\n obj: g1_1\nSubject To\n"
        " c1: = 0\n c2: g1_1 >= 1\n c3: 0 g2_1 >= 0\nEnd\n"
    )
    model = parse_lp_text(plp)
    assert model.rows[0].terms == []
    # a gtopt row whose name carries no class is classified by its columns
    gtopt = (
        "Minimize\n obj: generator_generation_1_1_1_1\nSubject To\n"
        " c1: generator_generation_1_1_1_1 >= 1\n mystery_9: martian_flux_1 >= 1\nEnd\n"
    )
    report = compare_models(model, parse_lp_text(gtopt))
    empty = _get(report, "row", "empty_row")
    assert empty.plp is not None and (empty.plp.count, empty.plp.empty) == (2, 2)
    assert model.columns["g2_1"].nnz == 0
    balance = _get(report, "row", "bus_balance")
    assert balance.gtopt is not None and balance.gtopt.count == 1
    assert balance.plp is not None and (balance.plp.count, balance.plp.nnz) == (1, 1)
    assert (balance.plp.coef_min, balance.plp.coef_max) == (1.0, 1.0)
    assert report.gtopt.unclassified_columns == {"martian_flux": 1}
    assert report.gtopt.unclassified_rows == {"martian_flux": 1}
    assert any("gtopt: only 50.00 % of the columns" in issue for issue in report.issues)
    assert not report.ok


def test_clean_pair_has_no_issue(report: ParityReport) -> None:
    # 1 of 27 PLP columns is unclassified: below the default 99 %
    assert any("plp: only 96.30 % of the columns" in issue for issue in report.issues)
    relaxed = compare_models(
        parse_lp_text(PLP_LP), parse_lp_text(GTOPT_LP), min_classified=90.0
    )
    assert not relaxed.issues
    assert relaxed.ok


def test_integrality_and_commitment_are_issues() -> None:
    gtopt = GTOPT_LP.replace(
        "Bounds",
        " commitment_logic_3_51_3_7: commitment_status_3_51_3_7"
        " - generator_generation_3_51_3_7 >= 0\nBounds",
    ).replace("End", "Binary\n commitment_status_3_51_3_7\nEnd")
    plp = PLP_LP.replace("End", "General\n g1_1\nSOS\n s1: S1:: g1_1:1 g2_1:2\nEnd")
    report = compare_models(
        parse_lp_text(plp), parse_lp_text(gtopt), min_classified=0.0
    )
    assert report.plp.integrality() == {"general (integer)": 1, "SOS": 1}
    assert report.gtopt.integrality() == {"binary": 1}
    text = "\n".join(report.issues)
    assert "plp: general (integer) section with 1 entries" in text
    assert "plp: SOS section with 1 entries" in text
    assert "gtopt: binary section with 1 entries" in text
    assert "gtopt: 1 columns of class 'commitment'" in text
    assert "gtopt: 1 rows of class 'commitment'" in text
    assert len(report.issues) == 5
    assert _get(report, "column", "commitment").forbidden


def test_same_dialect_on_both_sides(gtopt_lp: Path) -> None:
    report = compare(gtopt_lp, gtopt_lp, left_dialect=GTOPT)
    assert report.unmapped() == []
    assert {cls.status for cls in report.classes} == {"match"}
    assert report.ok


def test_unknown_dialect() -> None:
    with pytest.raises(ValueError, match="unknown dialect"):
        classify_model(parse_lp_text(GTOPT_LP), "ampl")


def test_as_dict_is_json_ready(report: ParityReport) -> None:
    data = report.as_dict()
    assert data["ok"] is False
    assert data["plp"]["classified_columns_pct"] == pytest.approx(100 * 26 / 27)
    by_name = {(cls["kind"], cls["class"]): cls for cls in data["classes"]}
    gen = by_name[("column", "generation")]
    assert gen["status"] == "differs"
    assert gen["plp"]["active"] == 2
    assert "_ids" not in gen["plp"]
    assert gen["diff"]["active"] == 1
    assert by_name[("column", "load")]["plp"] is None
    assert by_name[("row", "irrigation")]["gtopt"] is None
    assert ClassStats().as_dict()["coef_min"] is None


def test_empty_model_shares_are_100() -> None:
    empty = parse_lp_text("Minimize\n obj:\nEnd\n")
    report = compare_models(empty, empty)
    assert report.plp.classified_columns_pct == 100.0
    assert not report.classes


def test_relaxed_commitment_is_an_issue_without_a_binary_section() -> None:
    # status relaxed to [0, 1] in Bounds only: caught by the class name
    gtopt = GTOPT_LP.replace(
        "Bounds",
        " commitment_gen_upper_3_51_3_7: generator_generation_3_51_3_7"
        " - 20 commitment_status_3_51_3_7 <= 0\n"
        " commitment_x_constraint_3_51_3_7: commitment_startup_3_51_3_7 <= 1\n"
        "Bounds\n 0 <= commitment_status_3_51_3_7 <= 1",
    )
    report = compare_models(
        parse_lp_text(PLP_LP), parse_lp_text(gtopt), min_classified=0.0
    )
    assert report.gtopt.integrality() == {}
    assert report.issues == [
        "gtopt: 2 columns of class 'commitment'"
        " (commitment elements must not be in an SDDP phase LP)",
        "gtopt: 2 rows of class 'commitment'"
        " (commitment elements must not be in an SDDP phase LP)",
    ]
    user = _get(report, "row", "user_constraint")
    assert user.gtopt is not None and user.gtopt.count == 1  # my_rule only


def test_ranged_rows_and_infinite_limits_in_the_statistics() -> None:
    stats = ClassStats()
    stats.add_row("R", -1.0, 2, "1", 2.0)
    stats.add_row("R", 0.0, 2, "2", 5.0)
    stats.add_row("R", float("-inf"), 2, "3", float("inf"))
    stats.add_row("G", float("-inf"), 1, "4")
    stats.add_row("E", 0.0, 1, "5")
    assert (stats.ranged, stats.greater, stats.equal, stats.less) == (3, 1, 1, 0)
    assert stats.rhs_nonzero == 4
    assert (stats.rhs_min, stats.rhs_max) == (1.0, 5.0)  # infinities left out
    stats.add_column(0.0, 1.0, float("inf"), "1")
    stats.add_coef(float("inf"), in_column=True)
    stats.add_coef(0.0, in_column=False)
    assert (stats.obj_nonzero, stats.obj_min, stats.coef_min) == (1, None, None)

    lp = (
        "Minimize\n obj: generator_generation_1_1_1_1\nSubject To\n"
        " bus_balance_1_1_1_1: -1 <= generator_generation_1_1_1_1 <= 2\n"
        " bus_balance_2_1_1_1: generator_generation_1_1_1_1 >= -inf\nEnd\n"
    )
    report = compare_models(parse_lp_text(lp), parse_lp_text(lp), left_dialect=GTOPT)
    balance = _get(report, "row", "bus_balance")
    assert balance.gtopt is not None
    assert (balance.gtopt.ranged, balance.gtopt.greater) == (1, 1)
    assert (balance.gtopt.rhs_min, balance.gtopt.rhs_max) == (1.0, 2.0)
    json.dumps(report.as_dict(), allow_nan=False)  # no inf / nan anywhere


def test_range_diffs_tolerance() -> None:
    left, right = ClassStats(), ClassStats()
    left.add_coef(1.0, in_column=True)
    right.add_coef(1.0 + 1e-9, in_column=True)
    cls = ClassParity("column", "x", left, right)
    assert not cls.range_diffs()
    right.add_coef(1.001, in_column=True)
    assert cls.range_diffs() == ["coef"]
    left.add_column(0.0, 1.0, 3.0, "1")
    assert cls.range_diffs() == ["obj", "coef"]  # only one side has an objective
    assert not ClassParity("column", "x", left, None).range_diffs()
