# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The shared row-builder golden (C++ parity: test_ac_network.cpp)."""

from __future__ import annotations

import json
import runpy
import sys
from pathlib import Path

import pytest

from gtopt_check_fingerprint import _rows_golden as G

REPO = Path(__file__).resolve().parents[3]
GOLDEN = REPO / "test" / "fixtures" / "network_rows_golden.json"


def _golden() -> dict:
    return json.loads(GOLDEN.read_text(encoding="utf-8"))


def test_golden_is_current() -> None:
    assert _golden() == G.build_rows_golden(), (
        "regenerate: python -m gtopt_check_fingerprint._rows_golden "
        "test/fixtures/network_rows_golden.json"
    )


def test_python_builder_reproduces_every_row() -> None:
    golden = _golden()
    assert len(golden["branches"]) > 200
    for entry in golden["branches"]:
        assert G.golden_branch_row(entry) == entry["row"]
    for entry in golden["buses"]:
        assert G.golden_bus_row(entry) == entry["row"]
    assert golden["dc"][0]["row"].startswith("dc 7 1 2 ")


def test_review_case_row() -> None:
    row = _golden()["branches"][0]["row"]
    assert " 1.189509e-02 " in row


def test_writer_and_main(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    out = tmp_path / "g.json"
    G.write_rows_golden(out)
    assert json.loads(out.read_text(encoding="utf-8")) == G.build_rows_golden()
    out2 = tmp_path / "g2.json"
    monkeypatch.setattr(sys, "argv", ["_rows_golden", str(out2)])
    sys.modules.pop("gtopt_check_fingerprint._rows_golden", None)
    runpy.run_module("gtopt_check_fingerprint._rows_golden", run_name="__main__")
    assert out2.read_text(encoding="utf-8") == out.read_text(encoding="utf-8")
