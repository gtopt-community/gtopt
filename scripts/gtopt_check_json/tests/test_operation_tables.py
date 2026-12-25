# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""References from and to operation tables."""

from __future__ import annotations

import copy
from typing import Any

import pytest

from gtopt_check_json._reference_checks import check_element_references

_CASE: dict[str, Any] = {
    "system": {
        "junction_array": [{"uid": 1, "name": "j"}],
        "reservoir_array": [{"uid": 1, "name": "lake", "junction": "j"}],
        "flow_array": [{"uid": 1, "name": "river", "junction": "j"}],
        "volume_right_array": [
            {"uid": 1, "name": "ledger", "start_set_if": "t.x", "start_set": "t.x"}
        ],
        "flow_right_array": [{"uid": 1, "name": "right", "fmax_table": "t.x"}],
        "operation_table_array": [
            {
                "uid": 1,
                "name": "t",
                "inputs": [
                    {"name": "v", "volume": "lake"},
                    {"name": "q", "inflow": ["river"]},
                    {"name": "r", "right_in": "ledger"},
                ],
                "outputs": [{"name": "x", "expr": "v + q + r"}],
            }
        ],
    }
}


def _messages(case: dict[str, Any]) -> list[str]:
    return [f.message for f in check_element_references(case)]


def test_good_table_has_no_findings() -> None:
    assert not _messages(_CASE)


@pytest.mark.parametrize(
    ("index", "field", "value"),
    [(0, "volume", "pond"), (1, "inflow", ["creek"]), (2, "right_in", "none")],
)
def test_unknown_input_element(index: int, field: str, value: Any) -> None:
    case = copy.deepcopy(_CASE)
    case["system"]["operation_table_array"][0]["inputs"][index][field] = value
    (message,) = _messages(case)
    assert "OperationTable 't'" in message
    assert field in message


@pytest.mark.parametrize(
    ("array", "field"),
    [("flow_right_array", "fmin_table"), ("volume_right_array", "start_add")],
)
def test_unknown_output(array: str, field: str) -> None:
    case = copy.deepcopy(_CASE)
    case["system"][array][0][field] = "t.y"
    (message,) = _messages(case)
    assert f"{field}='t.y'" in message
