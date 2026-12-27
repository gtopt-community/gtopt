# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for tools/der_vad_study.py."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

import pytest

pytest.importorskip("numpy")
_SPEC = importlib.util.spec_from_file_location(
    "der_vad_study", Path(__file__).with_name("der_vad_study.py")
)
assert _SPEC is not None and _SPEC.loader is not None
dvs = importlib.util.module_from_spec(_SPEC)
sys.modules["der_vad_study"] = dvs
_SPEC.loader.exec_module(dvs)

PV30 = {
    "time_s": 47.2,
    "status": "ok",
    "obj": 12914.87410269956,
    "built_lines": 34,
    "bess_mwh": 0.0,
    "curt_pct": 0.0,
    "vmax": 1.06,
    "vmin": 0.94,
    "capex": 17.8,
    "xf_load": 0.994,
    "line_load": 1.0,
    "ac": {
        "peak": {"block": 44, "ac_vmin": 0.9429, "ac_vmax": 1.0753, "max_dv": 0.0191},
        "export": {"block": 9, "ac_vmin": 0.9478, "ac_vmax": 1.0661, "max_dv": 0.0168},
    },
    "ac_all": {"ac_vmin": 0.9429, "ac_vmax": 1.0774, "max_dv": 0.0202},
}
HOSTING = {
    "status": "ok",
    "summary": {"total_mw": 6.4617, "candidate_mw": 385.0, "binding_buses": 77},
}


def _cells(line: str) -> list[str]:
    assert line.startswith("|") and line.endswith("|")
    return [c.strip() for c in line[1:-1].split("|")]


def test_every_row_has_the_header_width():
    table = dvs.summary_table(
        {"HOSTING": HOSTING, "PV30": PV30, "BAD": {"status": "rc=3: boom"}}
    )
    lines = table.splitlines()
    ncol = len(dvs.TABLE_COLUMNS)
    assert len(lines) == 5
    for line in lines:
        assert len(_cells(line)) == ncol


def test_columns_carry_their_metric():
    lines = dvs.summary_table({"PV30": PV30}).splitlines()
    row = dict(zip(_cells(lines[0]), _cells(lines[2]), strict=True))
    assert row["Scenario"] == "PV30"
    assert row["obj"] == "12,915"
    assert row["capex"] == "18"
    assert row["built lines"] == "34"
    assert row["BESS MWh"] == "0.0"
    assert row["curt %"] == "0.0"
    assert row["Vmin"] == "0.94"
    assert row["Vmax"] == "1.06"
    assert row["T/D load"] == "0.994"
    assert row["line load"] == "1.0"
    assert row["AC Vmin/Vmax (peak, export)"] == "0.9429/1.0753"
    assert row["AC max dV"] == "0.0191"
    assert row["AC Vmax (all blocks)"] == "1.0774"


def test_hosting_row_reports_the_capacity():
    lines = dvs.summary_table({"HOSTING": HOSTING}).splitlines()
    cells = _cells(lines[2])
    assert cells[0] == "HOSTING"
    assert "6.4617 MW" in cells[1]
    assert "385.0 MW" in cells[1]
    assert "77 buses" in cells[1]


def test_failed_and_partial_rows():
    partial = {k: v for k, v in PV30.items() if k not in ("ac", "ac_all", "vmax")}
    partial["vmin"] = float("nan")
    lines = dvs.summary_table(
        {"BAD": {"status": "rc=3: " + "x" * 80}, "P": partial}
    ).splitlines()
    bad = _cells(lines[2])
    assert bad[0] == "BAD" and bad[1].startswith("rc=3") and len(bad[1]) == 40
    row = dict(zip(_cells(lines[0]), _cells(lines[3]), strict=True))
    assert row["Vmax"] == "-"
    assert row["Vmin"] == "-"
    assert row["AC Vmin/Vmax (peak, export)"] == "-/-"
    assert row["AC max dV"] == "-"
    assert row["AC Vmax (all blocks)"] == "-"
    # a HOSTING entry without a summary falls back to its status
    host = _cells(dvs.summary_table({"HOSTING": {"status": "ok"}}).splitlines()[2])
    assert host[:2] == ["HOSTING", "ok"]


def test_ac_vmax_excess():
    pairs = [
        ({}, {"b1": 1.05, "b2": 1.061}),
        ({}, {"b1": 1.077, "x": 2.0}),  # unlimited bus x is ignored
    ]
    vmax = {"B1": 1.06, "b2": 1.06, "b3": 1.06}
    assert dvs.ac_vmax_excess(pairs, vmax) == pytest.approx(0.017)
    assert dvs.ac_vmax_excess([({}, {"b1": 1.0})], vmax) == 0.0
    assert dvs.ac_vmax_excess([], vmax) == 0.0


def test_is_sink_leaves_managed_ev_to_the_customers():
    assert dvs.is_sink({"type": "export", "fcost": 40.0})
    assert dvs.is_sink({"sink_price": 0.0})
    assert not dvs.is_sink({"type": "ev", "sink_price": 0.0})
    assert not dvs.is_sink({"lmax": 1.0})


def test_set_vmax_margin():
    p: dict = {}
    dvs.set_vmax_margin(p, 0.0123456789)
    assert p["options"]["model_options"]["ldf_vmax_margin"] == 0.012346
    dvs.set_vmax_margin(p, 0.0)
    assert "ldf_vmax_margin" not in p["options"]["model_options"]


def test_parse_vmax_margin():
    assert dvs.parse_vmax_margin("auto") is None
    assert dvs.parse_vmax_margin(" AUTO ") is None
    assert dvs.parse_vmax_margin("0.015") == pytest.approx(0.015)
    with pytest.raises(dvs.argparse.ArgumentTypeError):
        dvs.parse_vmax_margin("-0.01")
    with pytest.raises(dvs.argparse.ArgumentTypeError):
        dvs.parse_vmax_margin("nan")
    with pytest.raises(ValueError):
        dvs.parse_vmax_margin("lots")


def test_calibrate_vmax_margin(monkeypatch, tmp_path):
    seen = {"v": 1.075}

    def fake(_planning, _out):
        return {"pairs": [({}, {"b": seen["v"]})], "summary": {}}

    monkeypatch.setattr(dvs, "ac_all_blocks", fake)
    p: dict = {}
    vmax = {"b": 1.06}
    new, excess = dvs.calibrate_vmax_margin(p, tmp_path, vmax, 0.0)
    assert excess == pytest.approx(0.015)
    assert new == pytest.approx(0.016)
    assert p["options"]["model_options"]["ldf_vmax_margin"] == pytest.approx(0.016)
    # a second step accumulates the remaining excess
    seen["v"] = 1.062
    new2, _ = dvs.calibrate_vmax_margin(p, tmp_path, vmax, new)
    assert new2 == pytest.approx(0.016 + 0.002 + 0.001)
    # within tolerance: unchanged
    seen["v"] = 1.06005
    new3, excess3 = dvs.calibrate_vmax_margin(p, tmp_path, vmax, new2)
    assert new3 == new2
    assert excess3 == pytest.approx(5e-5)
