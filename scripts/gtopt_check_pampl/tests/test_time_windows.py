# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``sum{b in W}`` / ``mean{b in W}``: the windows gtopt accepts."""

import pytest

from gtopt_check_pampl._checks import (
    Finding,
    Severity,
    check_linearity,
    check_time_windows,
    run_all_checks,
)

_FLOW = "flow('Q').flow"


def _only(findings: list[Finding]) -> Finding:
    assert len(findings) == 1
    return findings[0]


@pytest.mark.parametrize(
    "expr",
    [
        f"sum{{b in stage}} dur[b] * {_FLOW} <= 1",
        f"sum{{b in day}} {_FLOW} <= 1",
        f"sum{{b in week}} dur[b] * {_FLOW} <= 1",
        f"mean{{b in month}} {_FLOW} >= 140",
        "sum{b in rolling(12)} (commitment('U1').startup"
        "\n  + commitment('U2').startup) <= 3",
        f"mean{{ b in rolling( 0.5 ) }} {_FLOW} >= 140",
        "sum(generator(all).generation) <= 1",
    ],
)
def test_valid_windows(expr: str) -> None:
    source = f"constraint c: {expr};"
    assert not check_time_windows(source)
    assert not check_linearity(source)
    assert not [f for f in run_all_checks(source) if f.severity == Severity.CRITICAL]


@pytest.mark.parametrize(
    ("window", "text"),
    [
        ("year", "unknown time window 'year'"),
        ("rolling", "number of hours"),
        ("rolling()", "number of hours"),
        ("rolling(0)", "number of hours"),
        ("rolling(H)", "number of hours"),
        ("rolling(9000)", "number of hours"),
    ],
)
def test_bad_windows(window: str, text: str) -> None:
    source = f"# two lines\nconstraint c: sum{{b in {window}}} {_FLOW} <= 1;"
    finding = _only(check_time_windows(source, "f.pampl"))
    assert text in finding.message
    assert (finding.line, finding.file) == (2, "f.pampl")
    assert finding.check_id == "time_windows"
    assert finding.severity == Severity.CRITICAL


def test_mean_takes_no_duration() -> None:
    source = f"constraint c: mean{{b in month}} dur[b] * {_FLOW} >= 1;"
    finding = _only(check_time_windows(source))
    assert "already weights" in finding.message


def test_comments_and_text_are_not_read() -> None:
    source = (
        "# sum{b in year} x\n"
        f'constraint c "sum{{b in year}}": sum{{b in week}} {_FLOW} <= 1;'
    )
    assert not check_time_windows(source)


def test_a_mean_times_a_variable_is_not_linear() -> None:
    source = f"constraint c: mean{{b in week}} {_FLOW} * {_FLOW} <= 1;"
    assert check_linearity(source)
