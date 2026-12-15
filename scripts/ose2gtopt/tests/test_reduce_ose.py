# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reduce-network ose``: OSE2000's reduction configuration."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pytest

from ose2gtopt.builder import CaseBuild, Schedules
from ose2gtopt.main import main
from ose2gtopt.reader import fold
from ose2gtopt.reduce_ose import (
    keep_rule,
    read_keep_bars,
    reduce_like_ose,
    write_ose_reduction,
    zone_flags,
)


def _row(**cols: str) -> dict[str, str]:
    return {fold(k): v for k, v in cols.items()}


def _bar(name: str, zone: str, frdc: str = "F", aso: str = "*", tip: str = "STx"):
    return _row(BarNom=name, BarSis=zone, BarFRdc=frdc, BarRdcAso=aso, BarTip=tip)


def _build(names: list[str], lines: list[tuple[str, str, float]]) -> CaseBuild:
    return CaseBuild(
        planning={
            "options": {},
            "simulation": {
                "block_array": [{"uid": 1, "duration": 1.0}],
                "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            },
            "system": {
                "bus_array": [
                    {"uid": i + 1, "name": n, "voltage": 220.0}
                    for i, n in enumerate(names)
                ],
                "line_array": [
                    {
                        "uid": i + 1,
                        "name": f"l{i + 1}",
                        "bus_a": a,
                        "bus_b": b,
                        "voltage": 220.0,
                        "reactance": x,
                        "tmax_ab": 100.0,
                        "tmax_ba": 100.0,
                    }
                    for i, (a, b, x) in enumerate(lines)
                ],
                "demand_array": [{"uid": 1, "name": "d", "bus": "Tap 066"}],
            },
        },
        schedules=Schedules(),
        issues=[],
        summary={},
    )


ZONES = [
    _row(SisNomEle="Sistema", SisEleFOpe="T"),  # SisEleDat row: no Rdc columns
    _row(SisNomEle="Kept zone", SisRdcFOpe="T", SisRdcFAct="F"),
    _row(SisNomEle="Reduced zone", SisRdcFOpe="T", SisRdcFAct="T"),
    _row(SisNomEle="Other", SisRdcFOpe="F", SisRdcFAct="T"),
]


def test_zone_flags_and_keep_rule() -> None:
    zones = zone_flags(ZONES)
    assert zones == {"kept zone": False, "reduced zone": True}
    assert keep_rule(_bar("a", "Kept zone"), zones) == "zone"
    assert keep_rule(_bar("a", "Reduced zone", frdc="T", tip="TxT"), zones) is None
    assert keep_rule(_bar("a", "Other", frdc="T"), zones) == "BarFRdc"
    assert keep_rule(_bar("a", "Other", tip="TxT"), zones) == "TxT"
    assert keep_rule(_bar("a", "Other"), zones) is None


def test_read_keep_bars(tmp_path: Path) -> None:
    with_header = tmp_path / "a.csv"
    with with_header.open("w", newline="", encoding="utf-8") as fh:
        csv.writer(fh).writerows([["id", "Bar"], ["1", "Norte 220"], ["2", ""]])
    assert read_keep_bars(with_header) == ["Norte 220"]
    plain = tmp_path / "b.csv"
    plain.write_text("Norte 220\nSur 154\n", encoding="utf-8")
    assert read_keep_bars(plain) == ["Norte 220", "Sur 154"]
    empty = tmp_path / "c.csv"
    empty.write_text("", encoding="utf-8")
    assert not read_keep_bars(empty)


def test_reduce_like_ose() -> None:
    names = ["Main 220", "Tap 066", "Sub 066", "Far 066", "Zone 220", "Gone 220"]
    lines = [
        ("Main 220", "Tap 066", 1.0),
        ("Tap 066", "Sub 066", 1.0),
        ("Sub 066", "Zone 220", 1.0),
        ("Zone 220", "Far 066", 1.0),
        ("Zone 220", "Gone 220", 1.0),
    ]
    build = _build(
        names + ["Unlisted 220"], lines + [("Main 220", "Unlisted 220", 1.0)]
    )
    bars = [
        _bar("Main 220", "Other", tip="TxT"),
        # Tap -> Sub -> Main: a chain through a merged bar
        _bar("Tap 066", "Other", aso="Sub 066"),
        _bar("Sub 066", "Other", aso="Main 220"),
        # Far's chain loops: nearest kept bar
        _bar("Far 066", "Other", aso="Loop 066"),
        _bar("Loop 066", "Other", aso="Far 066"),
        _bar("Zone 220", "Kept zone"),
        _bar("Gone 220", "Reduced zone", aso="Zone 220"),
    ]
    report = reduce_like_ose(build, bars, ZONES, keep_bars=["far 066", "Nowhere 110"])
    kept = [b["name"] for b in build.planning["system"]["bus_array"]]
    assert kept == ["Main 220", "Far 066", "Zone 220", "Unlisted 220"]
    assert report.kept_by == {"TxT": 1, "keep_bars": 1, "no_row": 1, "zone": 1}
    assert report.merged_by == {"BarRdcAso": 3}
    assert report.keep_bars_unknown == ["Nowhere 110"]
    assert build.planning["system"]["demand_array"][0]["bus"] == "Main 220"
    assert report.buses == 4 and report.buses_full == 7
    assert any("Nowhere 110" in i for i in build.issues)
    assert len(report.busmap) == 7 and report.linemap


def test_reduce_like_ose_nearest_and_islands() -> None:
    names = ["Main 220", "Lost 066", "Iso 066", "Iso2 066"]
    build = _build(names, [("Main 220", "Lost 066", 1.0), ("Iso 066", "Iso2 066", 1.0)])
    bars = [
        _bar("Main 220", "Other", frdc="T"),
        _bar("Lost 066", "Other", aso="*"),
        _bar("Iso 066", "Other", aso="Iso2 066"),
        _bar("Iso2 066", "Other"),
    ]
    report = reduce_like_ose(build, bars, [])
    assert report.merged_by == {"island": 2, "nearest": 1}
    assert report.kept_by == {"BarFRdc": 1}
    with pytest.raises(ValueError, match="no bar is kept"):
        reduce_like_ose(_build(["A 220"], []), [_bar("A 220", "Other")], [])


def test_write_ose_reduction(tmp_path: Path) -> None:
    build = _build(["A 220", "B 066"], [("A 220", "B 066", 1.0)])
    report = reduce_like_ose(
        build, [_bar("A 220", "x", tip="TxT"), _bar("B 066", "x")], []
    )
    write_ose_reduction(report, tmp_path)
    data: dict[str, Any] = json.loads(
        (tmp_path / "reduce_ose_report.json").read_text(encoding="utf-8")
    )
    assert data["buses"] == 1 and "busmap" not in data
    assert (tmp_path / "busmap.csv").exists() and (tmp_path / "linemap.csv").exists()


def test_convert_reduce_ose(tmp_path: Path, flat_dir: Path) -> None:
    keep = tmp_path / "keep.csv"
    keep.write_text("bar\nNorte 220\nSur 154\n", encoding="utf-8")
    out = tmp_path / "red"
    argv = [
        "convert",
        str(flat_dir),
        "-o",
        str(out),
        "--last-stage",
        "2007-02",
        "--simulations",
        "1",
        "--method",
        "monolithic",
        "--reduce-network",
        "ose",
        "--keep-bars",
        str(keep),
    ]
    assert main(argv) == 0
    plan = json.loads((out / "red.json").read_text())
    names = {b["name"] for b in plan["system"]["bus_array"]}
    assert {"Norte 220", "Sur 154"} <= names
    report = json.loads((out / "reduce_ose_report.json").read_text())
    assert report["kept_by"]["keep_bars"] >= 1
