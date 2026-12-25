# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OperatingMap data in PAMPL.

Numeric sets, multi-dimensional params (list and table form), the
``table ... IN`` / ``read table`` statements and ``interp()`` / ``pwl()``
must pass the checker; their malformed forms must be flagged.
"""

from gtopt_check_pampl._checks import (
    Severity,
    check_linearity,
    check_param_declarations,
    compute_stats,
    run_all_checks,
)

VALID = """
set TGEN := 48.6 51.31;
set TCOND := 22 24.21 28;
param cop{TGEN, TCOND}:  22   24.21  28 :=
               48.6     0.60  0.52   .
               51.31    0.70  0.61   0.40 ;
param heat{TGEN} := 48.6 1.0 51.31 1.5;
set TG;
set TC;
param qcap{TG, TC};
table chiller IN "csv" "chiller.csv": [TG, TC], qcap ~ QCAP;
read table chiller;
constraint cap: interp(cop, 50, [24, 26]) * generator('g').generation
    + pwl(3, heat) * generator('g').generation <= 10;
"""


def _criticals(source: str) -> list[str]:
    return [
        f.message for f in run_all_checks(source) if f.severity == Severity.CRITICAL
    ]


def test_valid_operating_map_data_has_no_critical():
    assert _criticals(VALID) == []


def test_valid_data_has_no_warning():
    msgs = [f.message for f in run_all_checks(VALID) if f.severity == Severity.WARNING]
    assert not any("comparison operator" in m for m in msgs), msgs


def test_data_statements_are_not_constraints():
    stats = compute_stats(VALID)
    assert stats.num_constraints == 1


def test_interp_is_a_coefficient():
    assert not check_linearity(
        "constraint c: interp(cop, tg, 25) * generator('g').generation <= 5;"
    )


def test_ragged_table_is_flagged():
    src = """
set A := 1 2;
set B := 10 20;
param p{A, B}: 10 20 :=
  1 0.1 0.2
  2 0.4 ;
"""
    msgs = [f.message for f in check_param_declarations(src)]
    assert any("ragged table" in m for m in msgs), msgs


def test_ragged_list_is_flagged():
    src = "set A := 1 2; set B := 10 20; param p{A, B} := 1 10 0.5 2 20;"
    msgs = [f.message for f in check_param_declarations(src)]
    assert any("ragged list" in m for m in msgs), msgs


def test_key_off_the_set_is_flagged():
    src = "set A := 1 2; param p{A} := 3 0.5;"
    msgs = [f.message for f in check_param_declarations(src)]
    assert any("not a member of set 'A'" in m for m in msgs), msgs


def test_table_header_off_the_set_is_flagged():
    src = "set A := 1 2; set B := 10 20; param p{A, B}: 10 30 := 1 0.1 0.2;"
    msgs = [f.message for f in check_param_declarations(src)]
    assert any("column '30'" in m for m in msgs), msgs


def test_non_numeric_set_element_is_flagged():
    msgs = [f.message for f in check_param_declarations("set A := 1 x;")]
    assert any("is not a number" in m for m in msgs), msgs


def test_duplicate_set_element_is_flagged():
    msgs = [f.message for f in check_param_declarations("set A := 1 1;")]
    assert any("duplicate element" in m for m in msgs), msgs


def test_param_over_unknown_set_is_flagged():
    src = "set A := 1 2; param p{A, Z} := 1 1 0.5;"
    msgs = [f.message for f in check_param_declarations(src)]
    assert any("not a numeric set" in m for m in msgs), msgs


def test_read_without_table_is_flagged():
    msgs = [f.message for f in check_param_declarations("read table t;")]
    assert any("names no earlier table" in m for m in msgs), msgs


def test_malformed_table_is_flagged():
    msgs = [f.message for f in check_param_declarations('table t OUT "x.csv";')]
    assert any("Malformed table" in m for m in msgs), msgs


def test_stage_sets_still_checked():
    # The stage-set path is unchanged: a non-integer stage uid is flagged.
    src = "set S within stage := 1 2.5;"
    msgs = [f.message for f in check_param_declarations(src)]
    assert msgs, "a non-integer stage uid must be flagged"


def test_operating_map_param_is_a_coefficient():
    # operating_map has no LP column: its attributes are per-block data.
    assert not check_linearity(
        "constraint c: operating_map('m').ratio_2"
        " * carrier_process('ads').capainst >= 1;"
    )
