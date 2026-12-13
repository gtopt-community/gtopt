# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The generated Excel template against the C++ headers themselves.

``gtopt_shared/tests/test_json_contracts_sync.py`` checks ``FIELD_META``
and the options partitions against the bundled contract *snapshot*.
This module closes the loop on the other two ends: it parses
``include/gtopt/json/*.hpp`` directly (no snapshot in between), builds the
real workbook from that parse with ``igtopt``'s template builder, and
asserts that

* every ``System`` / ``Simulation`` array of the C++ contract has a sheet
  (bar the documented JSON-only ones) with one column per C++ field, each
  documented in ``FIELD_META`` (no "undocumented" placeholder column);
* every option of every ``options`` sub-object has an options-sheet row;
* every numeric column states its unit as a ``[unit]`` tag (the tag the
  element reference and the GUI catalog extract);
* the ``.introduction`` Sheet Guide lists every array sheet with a
  description.

A new C++ element, field or option therefore fails here until the
template (``gtopt_shared.field_meta`` / ``options_meta`` /
``igtopt._intro_sheet``) documents it.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import json_contracts as jc
from gtopt_shared import options_meta
from gtopt_shared.element_catalog import _UNIT_TAG_RE
from gtopt_shared.field_meta import FIELD_META
from igtopt._intro_sheet import SHEET_DESCRIPTIONS
from igtopt.template_builder import (
    TEMPLATE_EXCLUDED_ARRAYS,
    TemplateContract,
    _build_workbook,
)

REPO_ROOT = jc.find_repo_root(Path(__file__))

pytestmark = pytest.mark.skipif(
    REPO_ROOT is None, reason="gtopt C++ headers not available (wheel install)"
)

#: ``options`` sub-objects whose keys appear bare in the options sheet;
#: the prefixed ones come from ``options_meta.PREFIXED_OPTION_SECTIONS``.
_BARE_SECTIONS = frozenset(
    {"model_options", "sddp_options", "lp_matrix_options", "gas_options"}
)

#: C++ option fields with no options-sheet row on purpose
#: (contract type, field) -> reason.
_OPTION_ROW_WAIVERS = {
    ("LpMatrixOptions", "validation"): "nested JSON-only block",
    ("LpMatrixOptions", "solver_name"): "solver pin recorded in gtopt_state.json",
}

#: FIELD_META help types whose column holds a physical quantity.
_NUMERIC_TYPES = frozenset({"number", "number | array | filename"})


@pytest.fixture(scope="module")
def cpp_types() -> dict[str, dict[str, Any]]:
    """Contract types parsed straight from ``include/gtopt/json``."""
    assert REPO_ROOT is not None
    types = jc.parse_contract_headers(REPO_ROOT / "include" / "gtopt" / "json")
    assert "System" in types, "header parser found no System contract"
    return types


@pytest.fixture(scope="module")
def cpp_contract(cpp_types: dict[str, dict[str, Any]]) -> TemplateContract:
    return TemplateContract(types=cpp_types, source="headers")


@pytest.fixture(scope="module")
def workbook(cpp_contract: TemplateContract, tmp_path_factory: pytest.TempPathFactory):
    openpyxl = pytest.importorskip("openpyxl")
    path = tmp_path_factory.mktemp("tpl") / "template.xlsx"
    _build_workbook(path, cpp_contract)
    return openpyxl.load_workbook(path, read_only=True)


def _cpp_arrays(types: dict[str, dict[str, Any]]) -> dict[str, str]:
    out: dict[str, str] = {}
    for section in ("Simulation", "System"):
        nested = types[section]["nested"]
        out.update({k: v for k, v in nested.items() if k.endswith("_array")})
    return out


def _header(ws: Any) -> list[str]:
    row = next(ws.iter_rows(min_row=1, max_row=1, values_only=True))
    return [str(v) for v in row if v is not None]


def test_every_cpp_array_has_a_sheet(
    cpp_types: dict[str, dict[str, Any]], workbook: Any
) -> None:
    arrays = set(_cpp_arrays(cpp_types)) - TEMPLATE_EXCLUDED_ARRAYS
    missing = sorted(arrays - set(workbook.sheetnames))
    assert not missing, f"C++ arrays without a template sheet: {missing}"


def test_excluded_arrays_are_cpp_arrays(
    cpp_types: dict[str, dict[str, Any]],
) -> None:
    """A stale exclusion would hide a renamed array from the gate above."""
    assert TEMPLATE_EXCLUDED_ARRAYS <= set(_cpp_arrays(cpp_types))


def test_every_cpp_field_has_a_column(
    cpp_types: dict[str, dict[str, Any]], workbook: Any
) -> None:
    gaps: dict[str, list[str]] = {}
    for array, type_name in _cpp_arrays(cpp_types).items():
        if array in TEMPLATE_EXCLUDED_ARRAYS:
            continue
        header = set(_header(workbook[array]))
        missing = [f for f in cpp_types[type_name]["fields"] if f not in header]
        if missing:
            gaps[array] = missing
    assert not gaps, f"C++ fields without a template column: {gaps}"


def test_every_cpp_field_is_documented(cpp_contract: TemplateContract) -> None:
    """No column falls back to the "undocumented" placeholder help text."""
    gaps = {
        sheet: cpp_contract.undocumented(sheet) + cpp_contract.stale(sheet)
        for section in ("Simulation", "System")
        for sheet in cpp_contract.arrays(section)
    }
    gaps = {k: v for k, v in gaps.items() if v}
    assert not gaps, (
        f"FIELD_META (gtopt_shared/field_meta.py) lacks or has stale rows: {gaps}"
    )


def test_every_cpp_option_has_a_row(
    cpp_types: dict[str, dict[str, Any]], workbook: Any
) -> None:
    rows = {
        str(r[0])
        for r in workbook["options"].iter_rows(min_row=2, values_only=True)
        if r and r[0] is not None
    }
    prefix_of = {sec: pfx for pfx, sec in options_meta.PREFIXED_OPTION_SECTIONS.items()}
    po = cpp_types["PlanningOptions"]
    missing = [
        f
        for f in po["fields"]
        if f not in po["nested"]
        and f not in rows | options_meta.LEGACY_OPTION_KEY_ALIASES
    ]
    for section, contract in po["nested"].items():
        if section == "variable_scales":
            if section not in rows:
                missing.append(section)
            continue
        assert section in _BARE_SECTIONS or section in prefix_of, (
            f"options.{section}: new options sub-object — route it in igtopt "
            "(_nest_sub_options) and options_meta.PREFIXED_OPTION_SECTIONS"
        )
        prefix = prefix_of.get(section, "")
        for f in cpp_types[contract]["fields"]:
            if (
                f in jc.DEPRECATED_KEYS.get(contract, {})
                or f in jc.REMOVED_KEYS.get(contract, {})
                or (contract, f) in _OPTION_ROW_WAIVERS
            ):
                continue
            if prefix + f not in rows:
                missing.append(f"{section}.{f} (row {prefix + f})")
    assert not missing, f"C++ options without an options-sheet row: {missing}"


def test_option_rows_are_described(workbook: Any) -> None:
    blank = [
        r[0]
        for r in workbook["options"].iter_rows(min_row=2, values_only=True)
        if r and r[0] is not None and not (len(r) > 2 and r[2])
    ]
    assert not blank, f"options-sheet rows without a description: {blank}"


@pytest.mark.parametrize("sheet", sorted(FIELD_META))
def test_numeric_columns_state_units(sheet: str) -> None:
    unitless = [
        name
        for name, jtype, _req, desc, _ex in FIELD_META[sheet]
        if jtype in _NUMERIC_TYPES and not _UNIT_TAG_RE.search(desc)
    ]
    assert not unitless, (
        f"{sheet}: numeric columns without a [unit] tag in FIELD_META: "
        f"{unitless} (use [p.u.] / [count] / [0/1] for dimensionless values)"
    )


@pytest.mark.parametrize("sheet", sorted(FIELD_META))
def test_descriptions_are_complete(sheet: str) -> None:
    """Catch descriptions cut short by an earlier generator ("...…")."""
    cut = [row[0] for row in FIELD_META[sheet] if row[3].rstrip().endswith("…")]
    assert not cut, f"{sheet}: truncated descriptions: {cut}"


def test_intro_sheet_guides_every_array(
    cpp_types: dict[str, dict[str, Any]], workbook: Any
) -> None:
    undescribed = sorted(set(_cpp_arrays(cpp_types)) - set(SHEET_DESCRIPTIONS))
    assert not undescribed, (
        f"arrays without a SHEET_DESCRIPTIONS entry (igtopt/_intro_sheet.py): "
        f"{undescribed}"
    )
    assert not set(SHEET_DESCRIPTIONS) - set(_cpp_arrays(cpp_types)), "stale entries"
    guide = {
        str(r[0])
        for r in workbook[".introduction"].iter_rows(values_only=True)
        if r and r[0] is not None and len(r) > 2 and r[2]
    }
    sheets = set(_cpp_arrays(cpp_types)) - TEMPLATE_EXCLUDED_ARRAYS
    assert sheets <= guide, f"Sheet Guide misses {sorted(sheets - guide)}"
