# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--contingency-mode`` / ``--plexos-sd-limits``: endogenous N-1.

With gtopt's N-1 on, the PLEXOS ``SD_*`` security rows (the ``security``
UC family) are dropped by default and ``system.contingency_array`` is
written (empty, or from ``--contingency-file``).  The default (mode
``off``) leaves the planning and the SD rows untouched.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._contingency import (
    apply_contingency_options,
    load_contingency_file,
    resolve_sd_limits,
    security_families_off,
)
from plexos2gtopt.gtopt_writer import uc_selected
from plexos2gtopt.main import make_parser

_UCS = [
    {"name": "SD_2026010101_A_B", "expression": "line('a_b').flow <= 100"},
    {"name": "2025126719_C_D", "expression": "line('c_d').flow <= 50"},
    {"name": "G1_min", "expression": "generator('g1').generation >= 10"},
]


def _kept(sd_limits: str) -> list[str]:
    off = security_families_off(sd_limits)
    return [uc["name"] for uc in _UCS if uc_selected(uc, off=off)]


def test_default_off_keeps_everything() -> None:
    planning: dict[str, Any] = {"options": {}, "system": {}}
    report = apply_contingency_options(planning, mode="off", sd_limits=None)
    assert report == {"mode": "off", "sd_limits": "keep", "contingencies": 0}
    assert planning == {"options": {}, "system": {}}
    assert _kept("keep") == [uc["name"] for uc in _UCS]


def test_preventive_replaces_sd_rows_with_empty_array() -> None:
    planning: dict[str, Any] = {"options": {}, "system": {}}
    report = apply_contingency_options(planning, mode="preventive", sd_limits=None)
    assert report["sd_limits"] == "replace"
    assert planning["options"]["model_options"]["contingency_mode"] == "preventive"
    assert planning["system"]["contingency_array"] == []
    assert _kept("replace") == ["G1_min"]


def test_explicit_keep_and_contingency_file(tmp_path: Path) -> None:
    ctg = [{"uid": 1, "name": "N-1 a_b", "lines": ["a_b"]}]
    path = tmp_path / "ctg.json"
    path.write_text(json.dumps({"contingency_array": ctg}), encoding="utf-8")
    planning: dict[str, Any] = {"system": {}}
    report = apply_contingency_options(
        planning, mode="report", sd_limits="keep", contingency_file=path
    )
    assert report == {"mode": "report", "sd_limits": "keep", "contingencies": 1}
    assert planning["system"]["contingency_array"] == ctg
    assert planning["options"]["model_options"]["contingency_mode"] == "report"
    # a plain list is accepted too
    path.write_text(json.dumps(ctg), encoding="utf-8")
    assert load_contingency_file(path) == ctg


def test_replace_with_mode_off_warns(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING):
        assert resolve_sd_limits("off", "replace") == "replace"
    assert "nothing replaces them" in caplog.text


@pytest.mark.parametrize(
    ("mode", "sd_limits", "contents"),
    [
        ("corrective", None, None),
        ("preventive", "drop", None),
        ("preventive", None, '{"contingency_array": 3}'),
    ],
)
def test_bad_values_are_rejected(
    tmp_path: Path, mode: str, sd_limits: str | None, contents: str | None
) -> None:
    path = None
    if contents is not None:
        path = tmp_path / "bad.json"
        path.write_text(contents, encoding="utf-8")
    with pytest.raises(ValueError):
        apply_contingency_options(
            {"system": {}}, mode=mode, sd_limits=sd_limits, contingency_file=path
        )


def test_cli_flags() -> None:
    args = make_parser().parse_args(
        ["case.xml", "--contingency-mode", "preventive", "--plexos-sd-limits", "keep"]
    )
    assert args.contingency_mode == "preventive"
    assert args.plexos_sd_limits == "keep"
    assert args.contingency_file is None
    default = make_parser().parse_args(["case.xml"])
    assert default.contingency_mode == "off"
    assert default.plexos_sd_limits is None
