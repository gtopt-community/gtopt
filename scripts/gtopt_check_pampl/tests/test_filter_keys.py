# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""`sum(class(all : key ...))` filter keys agree with gtopt.

gtopt fails the build on a predicate whose key the class does not
declare (``register_ampl_filter_key_schemas``).  ``FILTER_KEYS`` mirrors
that schema; both are kept equal to the docs/user-constraints.md §5
metadata table (the C++ side by ``test_pampl_doc_claims.cpp``).
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from gtopt_check_pampl._checks import (
    FILTER_KEYS,
    Severity,
    check_filter_keys,
    run_all_checks,
)

DOCS = Path(__file__).resolve().parents[3] / "docs" / "user-constraints.md"


def _doc_table() -> dict[str, frozenset[str]]:
    if not DOCS.is_file():
        pytest.skip("checkout files not available (installed package)")
    lines = DOCS.read_text(encoding="utf-8").splitlines()
    start = next(i for i, line in enumerate(lines) if line.startswith("| element "))
    table: dict[str, frozenset[str]] = {}
    for line in lines[start + 2 :]:
        if not line.startswith("|"):
            break
        classes, keys = line.strip("|").split("|", 1)
        key_set = frozenset(re.findall(r"`([^`]+)`", keys))
        for cls in classes.split(","):
            table[cls.strip()] = key_set
    return table


def test_filter_keys_match_the_doc_table() -> None:
    assert _doc_table() == FILTER_KEYS


@pytest.mark.parametrize(
    "expr",
    [
        "sum(generator(all : type = 'thermal').generation) <= 1",
        "sum(generator(all : fuel = 'GAS' and bus = 2).generation) <= 1",
        "sum(generator(all : fuel in {'GAS', 'COAL'}).generation) <= 1",
        "sum(generator(all, type='thermal').generation) <= 1",
        "sum(line(all : type != 'dc' && bus_a >= 2).flow) <= 1",
        "sum(gas_pipe(all : gas_node_a = 3).flow) <= 1",
        "sum(generator(all : type = 'and fual = x').generation) <= 1",
        "sum(generator(all).generation) <= 1",
    ],
)
def test_valid_keys_pass(expr: str) -> None:
    assert not check_filter_keys(f"constraint c: {expr};")


@pytest.mark.parametrize(
    ("expr", "key", "cls", "valid"),
    [
        (
            "sum(generator(all : fual = 'GAS').generation) <= 1",
            "fual",
            "generator",
            "bus, fuel, type",
        ),
        (
            "sum(generator(all : type = 'x' and color = 'red').generation) <= 1",
            "color",
            "generator",
            "bus, fuel, type",
        ),
        (
            "sum(demand(all : fuel = 'GAS').load) <= 1",
            "fuel",
            "demand",
            "bus, type",
        ),
        (
            "sum(waterway(all : type = 'x').flow) <= 1",
            "type",
            "waterway",
            "(none: no filter metadata)",
        ),
    ],
)
def test_unknown_keys_are_critical(expr: str, key: str, cls: str, valid: str) -> None:
    findings = check_filter_keys(f"constraint c: {expr};", "f.pampl")
    assert len(findings) == 1
    finding = findings[0]
    assert finding.severity is Severity.CRITICAL
    assert finding.check_id == "filter_keys"
    assert f"'{key}' is not a filter key of {cls}" in finding.message
    assert f"valid keys: {valid}" in finding.message
    assert finding.line == 1
    assert finding.file == "f.pampl"


def test_comments_and_unknown_classes_are_ignored() -> None:
    source = (
        "# sum(generator(all : fual = 1).generation)\n"
        "constraint c: sum(widget(all : fual = 1).x) <= 1;\n"
    )
    assert not check_filter_keys(source)


def test_line_number_of_a_later_statement() -> None:
    source = (
        "constraint a: generator('G1').generation <= 1;\n"
        "constraint b:\n"
        "  sum(generator(all : zone = 2).generation) <= 1;\n"
    )
    findings = check_filter_keys(source)
    assert [f.line for f in findings] == [3]


def test_run_all_checks_includes_filter_keys() -> None:
    findings = run_all_checks(
        "constraint c: sum(generator(all : fual = 1).generation) <= 1;",
        enabled_checks={"filter_keys"},
    )
    assert [f.check_id for f in findings] == ["filter_keys"]


def test_unterminated_filter_reads_to_the_end() -> None:
    findings = check_filter_keys("constraint c: sum(generator(all : fual = 1")
    assert len(findings) == 1
