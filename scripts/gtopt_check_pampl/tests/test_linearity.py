# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Products, param indexing and attribute vocabulary vs the C++ parser.

``check_linearity`` mirrors ``ConstraintParser::multiply_terms``: params
are coefficients (param x param and param x variable are linear), only
variable x variable is rejected; a divisor must be a numeric constant; a
param may be indexed only by ``[month]``.  The registry tests keep
``LP_VARIABLES`` / ``PARAM_ATTRIBUTES`` in step with the C++ sources.
"""

from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path

import pytest

from gtopt_check_pampl._checks import (
    LP_VARIABLES,
    PARAM_ATTRIBUTES,
    Severity,
    check_element_references,
    check_linearity,
    run_all_checks,
)
from gtopt_check_pampl._config import CHECK_DEFAULTS

REPO_ROOT = Path(__file__).resolve().parents[3]


def _messages(source: str) -> list[str]:
    return [f.message for f in check_linearity(source)]


# ── Accepted: params are coefficients ────────────────────────────────────────


@pytest.mark.parametrize(
    "expr",
    [
        "generator('G1').generation >= a * b",
        "2 * a * b * generator('G1').generation <= 10",
        "generator('G1').generation * a - b * generator('G2').generation <= 0",
        "(a + 2) * generator('G1').generation <= 10",
        "generator('G1').generation <= pct_elec * seasonal[month]",
        "generator('G1').generation <= pct_elec * seasonal",
        "seasonal[month] * generator('G1').generation + cap[month] <= 5",
        "generator('g').generation * block.duration <= 3",
        "[1, 2] * generator('g').generation <= 3",
        "generator('g').generation / 2 <= 3",
        "abs(generator('g').generation - a * b) <= 3",
        "max(generator('g').generation, a) <= 3",
        "sum{b in stage} dur[b] * waterway('w').flow <= 3, for(stage in {1})",
        "sum(generator(all).generation) <= k * 300",
        "state(reservoir('R').efin) >= a * b",
        "{{ k }} * generator('g').generation <= 3",
        "-a * -b * generator('G1').generation >= +3",
        # element parameters are coefficients (per-block data)
        "generator('G1').heat_rate * generator('G1').generation <= 10",
        "carrier_process('p').capainst * operating_map('m').ratio_2 >= 0",
        "generator('G').heat_rate * generator('G').gcost * demand('d').load <= 9",
        "generator('G').heat_rate * (generator('G1').generation + a) <= 9",
    ],
)
def test_linear_products_pass(expr: str) -> None:
    assert not _messages(f"constraint r: {expr};")


def test_documented_param_product_example_passes() -> None:
    src = (
        "param pct_elec = 35;\n"
        "param seasonal[month] = [0,0,0,100,100,100,100,100,100,100,0,0];\n"
        "constraint seasonal_limit:\n"
        "  generator('G1').generation <= pct_elec * seasonal[month];\n"
    )
    findings = run_all_checks(src)
    assert not [f for f in findings if f.severity == Severity.CRITICAL]


def test_header_clauses_are_skipped() -> None:
    src = (
        'constraint r "desc" penalty 100 rhs [1, 2] scope block:\n'
        "  a * b * generator('g').generation <= 3;\n"
    )
    assert not _messages(src)


@pytest.mark.parametrize(
    "clause",
    ["rhs [[1, 2, 3], [4, 5, 6]]", 'rhs "cap_profile"', "rhs [[a, 2*a], [3]]"],
)
def test_multi_stage_and_field_rhs_headers_pass(clause: str) -> None:
    src = (
        "param a = 1;\n"
        f"constraint r penalty 100 {clause}:\n"
        "  generator('g').generation <= 0;\n"
    )
    assert not _messages(src)
    findings = run_all_checks(src)
    assert not [f for f in findings if f.severity == Severity.CRITICAL], findings


# ── Rejected, as gtopt rejects them ──────────────────────────────────────────


@pytest.mark.parametrize(
    "expr",
    [
        "generator('G1').generation * generator('G2').generation <= 1",
        "a * generator('G1').generation * line('L').flow <= 1",
        "(a + generator('G1').generation) * line('L').flow <= 1",
        "options.scale_objective * generator('g').generation <= 3",
        "state(reservoir('R').volume) * reservoir('R').volume <= 3",
    ],
)
def test_variable_times_variable_is_flagged(expr: str) -> None:
    msgs = _messages(f"constraint r: {expr};")
    assert len(msgs) == 1
    assert "Non-linear product" in msgs[0]


def test_nonlinear_reports_operator_line() -> None:
    src = "constraint r:\n  generator('a').generation\n  * generator('b').generation <= 1;"
    findings = check_linearity(src, "f.pampl")
    assert [(f.line, f.file, f.severity) for f in findings] == [
        (3, "f.pampl", Severity.CRITICAL)
    ]


@pytest.mark.parametrize(
    "expr",
    ["generator('G1').generation / a <= 1", "generator('G').load / (1 + 2 * k) <= 1"],
)
def test_division_by_param_is_flagged(expr: str) -> None:
    msgs = _messages(f"constraint r: {expr};")
    assert len(msgs) == 1
    assert "Division by a non-constant" in msgs[0]


@pytest.mark.parametrize(
    ("expr", "fragment"),
    [
        ("[1, 2] * [3, 4] * generator('g').generation <= 1", "both sides of '*' are"),
        (
            "[1, 2] * (generator('a').generation + generator('b').generation) <= 1",
            "multiplies a sum of terms",
        ),
        ("[1, 2] * (generator('a').generation + 5) <= 1", "multiplies a sum"),
        (
            "block.duration * block.duration * generator('g').generation <= 1",
            "'block.duration * block.duration'",
        ),
        ("generator('g').generation / (2 - 2) <= 1", "Division by zero"),
        ("generator('g').generation / (-2 + 2) <= 1", "Division by zero"),
        ("generator('g').generation / 0 <= 1", "Division by zero"),
    ],
)
def test_profile_duration_and_zero_divisor_match_cpp(expr: str, fragment: str) -> None:
    """The other products ``ConstraintParser`` rejects at parse time."""
    msgs = _messages(f"constraint r: {expr};")
    assert len(msgs) == 1
    assert fragment in msgs[0]


@pytest.mark.parametrize(
    "expr",
    [
        "1 <= abs(generator('g').generation) <= 5",
        "5 >= max(generator('g').generation, 2) >= 1",
        "1 <= 2 * min(generator('g').generation, 9) <= 5",
    ],
)
def test_wrapper_in_range_is_flagged(expr: str) -> None:
    msgs = _messages(f"constraint r: {expr};")
    assert len(msgs) == 1
    assert "inside a range constraint" in msgs[0]


def test_if_and_plain_range_pass() -> None:
    assert not _messages("constraint r: 1 <= generator('g').generation <= 5;")
    assert not _messages("constraint r: abs(generator('g').generation) <= 5;")


@pytest.mark.parametrize(
    "expr",
    [
        "[1, 2] * 3 * generator('g').generation <= 1",
        "[1, 2] * k * generator('g').generation <= 1",
        "2 * block.duration * generator('g').generation <= 1",
        "k_dry * block.duration * generator('g').generation <= 1",
        "generator('g').generation / (6 / 2) <= 1",
        "waterway('W').flow >= a + k_dry * flow('F').flow",
        "waterway('W').flow >= a + k_dry[month] * flow('F').flow",
    ],
)
def test_scaled_profile_and_duration_pass(expr: str) -> None:
    assert not _messages(f"constraint r: {expr};")


@pytest.mark.parametrize("index", ["1", "stage", "b"])
def test_only_month_may_index_a_param(index: str) -> None:
    msgs = _messages(f"constraint r: generator('G1').generation <= p[{index}];")
    assert len(msgs) == 1
    assert "only '[month]'" in msgs[0]


@pytest.mark.parametrize(
    "src",
    [
        "param a = 2;",
        "constraint r generator('g').generation <= 3;",  # no colon
        "constraint r: if stage.month = 1 then (generator('g').generation) <= 3;",
        "constraint r: generator('g').generation <= 3 @ 4;",
        "constraint r: generator('g').generation <= (3;",
        "constraint r: generator('g') <= 3;",
        "constraint r: generator('g'). <= 3;",
        "constraint r: generator('g').generation <= p[month;",
        "constraint r: sum{b in stage <= 3;",
        "constraint r: max(1, 2 <= 3;",
        "constraint r: <= 3;",
    ],
)
def test_unmodelled_or_broken_statements_are_skipped(src: str) -> None:
    assert not _messages(src)


def test_linearity_is_a_default_check() -> None:
    assert CHECK_DEFAULTS["linearity"] == "true"
    findings = run_all_checks(
        "constraint r: generator('a').generation * generator('b').generation <= 1;",
        enabled_checks={"linearity"},
    )
    assert [f.check_id for f in findings] == ["linearity"]


# ── Attribute vocabulary ─────────────────────────────────────────────────────


@pytest.mark.parametrize(
    "ref",
    [
        "reservoir('R').efin",
        "reservoir('R').eini",
        "reservoir('R').soft_emin",
        "battery('B').efin",
        "generator('G').pmax",
        "line('L').reactance",
        "volume_right('V').saving",
        "bus('B').angle",
    ],
)
def test_known_attributes_are_not_noted(ref: str) -> None:
    assert not check_element_references(f"constraint r: {ref} >= 0;")


def test_unknown_attribute_is_still_noted() -> None:
    findings = check_element_references("constraint r: reservoir('R').bogus >= 0;")
    assert [f.severity for f in findings] == [Severity.NOTE]


# ── Drift gates against the C++ sources ──────────────────────────────────────

_SOURCE_DIR = REPO_ROOT / "source"
_INCLUDE_DIR = REPO_ROOT / "include" / "gtopt"
_RE_NAME_CONST = re.compile(r"\b(\w+Name)\s*(?:=\s*)?\{?\s*\"([A-Za-z_0-9]+)\"")


def _cpp_files() -> list[Path]:
    return sorted(_SOURCE_DIR.glob("*.cpp")) + sorted(_INCLUDE_DIR.glob("*.hpp"))


def _split_args(text: str) -> list[str]:
    parts: list[str] = []
    depth = 0
    cur: list[str] = []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur).strip())
    return parts


def _cpp_ampl_variable_names() -> set[str]:
    """Third argument of every ``add_ampl_variable(...)`` call."""
    texts = [f.read_text(encoding="utf-8") for f in _cpp_files()]
    consts: dict[str, set[str]] = {}
    for text in texts:
        for sym, val in _RE_NAME_CONST.findall(text):
            consts.setdefault(sym, set()).add(val)
    names: set[str] = set()
    for text in texts:
        for m in re.finditer(r"add_ampl_variable\s*\(", text):
            depth, j = 1, m.end()
            while depth and j < len(text):
                depth += {"(": 1, ")": -1}.get(text[j], 0)
                j += 1
            args = _split_args(text[m.end() : j - 1])
            if len(args) < 3:
                continue
            arg = args[2].rsplit("::", 1)[-1]
            if arg.startswith('"'):
                names.add(arg.strip('"'))
            else:
                names |= consts.get(arg, set())
    return names


@pytest.mark.skipif(
    not _SOURCE_DIR.is_dir(), reason="C++ sources not available (installed wheel)"
)
def test_every_cpp_ampl_variable_is_known() -> None:
    names = _cpp_ampl_variable_names()
    assert {"efin", "eini", "generation", "volume"} <= names
    assert sorted(names - LP_VARIABLES) == []


@pytest.mark.skipif(
    not (REPO_ROOT / "tools" / "check_ampl_dispatch.py").is_file(),
    reason="tools/check_ampl_dispatch.py not available",
)
def test_every_cpp_param_attribute_is_known() -> None:
    spec = importlib.util.spec_from_file_location(
        "check_ampl_dispatch", REPO_ROOT / "tools" / "check_ampl_dispatch.py"
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules.setdefault("check_ampl_dispatch", mod)
    spec.loader.exec_module(mod)
    params_by_class, _, _ = mod.parse_cpp_registry(
        (_SOURCE_DIR / "ampl_dispatch_registry.cpp").read_text(encoding="utf-8"),
        mod.build_header_literal_map(_INCLUDE_DIR),
    )
    params = set().union(*params_by_class.values())
    assert "pmax" in params
    assert sorted(params - PARAM_ATTRIBUTES) == []


@pytest.mark.skipif(
    not _INCLUDE_DIR.is_dir(), reason="C++ headers not available (installed wheel)"
)
def test_documented_attribute_table_is_known() -> None:
    # The attribute contract moved from constraint_expr.hpp's header
    # comment to docs/user-constraints.md §3 (one table, checked against
    # the C++ registries by test_user_constraint_attr_catalogue.cpp).
    docs = _INCLUDE_DIR.parent.parent / "docs" / "user-constraints.md"
    if not docs.is_file():
        pytest.skip("docs/user-constraints.md not available")
    text = docs.read_text(encoding="utf-8")
    section = text[text.index("\n## 3. ") : text.index("\n## 4. ")]
    table = section[section.index("| Element type | Variable |") :]
    words: set[str] = set()
    for line in table.splitlines()[2:]:
        if not line.startswith("|"):
            break
        cols = line.split("|")
        words |= set(re.findall(r"`([a-z_][a-z_0-9]*)`", cols[2] + cols[3]))
    assert "efin" in words
    assert sorted(words - LP_VARIABLES - PARAM_ATTRIBUTES) == []
