# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A 4-bus feeder in the IEEE European LV Test Feeder CSV layout.

Hand-made for the tests (not IEEE data): 11 kV source, a 0.4 MVA
Dyn transformer to 0.416 kV, three line sections and three single-phase
loads with 1-minute shapes (two ``useactual`` kW shapes and one per-unit
shape), one of them written in the reduced model's ``bus.node`` form.
"""

from __future__ import annotations

import csv
from pathlib import Path
from typing import Any

NPTS = 1440


def _csv(path: Path, rows: list[list[Any]]) -> None:
    with path.open("w", encoding="utf-8", newline="") as fh:
        csv.writer(fh).writerows(rows)


def _xlsx(path: Path, rows: list[list[Any]]) -> None:
    import openpyxl  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    assert ws is not None
    for r in rows:
        ws.append(r)
    wb.save(path)


def shape_values(k: int) -> list[float]:
    """Deterministic 1-minute shape *k* (kW for k = 1, 2; p.u. for 3)."""
    if k == 3:
        return [0.5 if m < 720 else 1.0 for m in range(NPTS)]
    return [(k + 1.0) * (1.0 + (m // 60) / 23.0) for m in range(NPTS)]


def write_feeder(
    root: Path, *, xlsx: bool = False, profile_dir: str = "Load Profiles"
) -> Path:
    """Write the fixture under *root*; return the feeder directory."""
    folder = root / "feeder"
    (folder / profile_dir).mkdir(parents=True, exist_ok=True)
    _csv(
        folder / "LineCodes.csv",
        [
            ["# Line Codes defined by matrix values"],
            ["Name", "nphases", "R1", "X1", "R0", "X0", "C1", "C0", "Units"],
            ["4c_70", 3, 0.446, 0.071, 1.505, 0.083, 0, 0, "km"],
            ["2c_16", 3, 1.15, 0.088, 1.2, 0.088, 0, 0, "km"],
        ],
    )
    lines = [
        ["#   Line   definitions   "],
        ["Name", "Bus1", "Bus2", "Phases", "Length", "Units", "LineCode"],
        ["LINE1", 1, 2, "ABC", 100.0, "m", "4c_70"],
        ["LINE2", 2, 3, "ABC", 50.0, "m", "2C_16"],
        ["LINE3", 2, 4, "ABC", 80.0, "m", "4c_70"],
    ]
    loads = [
        ["#  Loads "],
        ["#  Model 1 is constant PQ"],
        [
            "Name",
            "numPhases",
            "Bus",
            "phases",
            "kV",
            "Model",
            "Connection",
            "kW",
            "PF",
            "Yearly",
        ],
        ["LOAD1", 1, 3, "A", 0.23, 1, "wye", 1, 0.95, "Shape_1"],
        ["LOAD2", 1, 4.2, "B", 0.23, 1, "wye", 1, 0.95, "Shape_2"],
        ["LOAD3", 1, 4, "C", 0.23, 1, "wye", 5, 1.0, "Shape_3"],
    ]
    if xlsx:
        _xlsx(folder / "Lines.xlsx", lines)
        _xlsx(folder / "Loads.xlsx", loads)
    else:
        _csv(folder / "Lines.csv", lines)
        _csv(folder / "Loads.csv", loads)
    _csv(
        folder / "LoadShapes.csv",
        [
            ["# Load Shapes"],
            ["Name", "npts", "minterval", "File", "useactual"],
            ["Shape_1", NPTS, 1, "Load_profile_1.csv", "TRUE"],
            ["Shape_2", NPTS, 1, "Load_profile_2.csv", "TRUE"],
            ["Shape_3", NPTS, 1, "Load_profile_3.csv", "FALSE"],
        ],
    )
    for k in (1, 2, 3):
        rows: list[list[Any]] = [["time", "mult"]]
        rows += [
            [f"{m // 60:02d}:{m % 60:02d}:00", v] for m, v in enumerate(shape_values(k))
        ]
        _csv(folder / profile_dir / f"Load_profile_{k}.csv", rows)
    (folder / "Source.csv").write_text(
        "# Source impedance\n[Source]\nVoltage=11 kV\npu=1.05 \nISC3=3000 A\nISC1=5 A\n",
        encoding="utf-8",
    )
    _csv(
        folder / "Transformer.csv",
        [
            ["# Substation transformer connected Delta/grounded-wye"],
            [
                "Name",
                " phases",
                " bus1",
                " bus2",
                " kV_pri",
                " kV_sec",
                " MVA",
                " Conn_pri",
                " Conn_sec",
                " %XHL",
                "% resistance",
            ],
            ["TR1", 3, "SourceBus", 1, 11, 0.416, 0.4, " Delta", " Wye", 4, 0.4],
        ],
    )
    _csv(
        folder / "Buscoords.csv",
        [["#Bus Coordinates"], ["Busname", " x", " y"], [1, 0.0, 0.0], [2, 10.0, 0.0]],
    )
    return folder
