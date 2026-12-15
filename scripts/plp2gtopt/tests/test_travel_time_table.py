# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt --travel-time-table: fills fields, default output unchanged."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.plp2gtopt import convert_plp_case

_CASE = Path(__file__).resolve().parents[2] / "cases" / "plp_hydro_4b"


def _convert(out_dir: Path, table: Path | None = None) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    opts: dict[str, Any] = {
        "input_dir": _CASE,
        "output_dir": out_dir,
        "output_file": out_dir / "case.json",
        "hydrologies": "1",
    }
    if table is not None:
        opts["travel_time_table"] = table
    convert_plp_case(opts)
    data: dict[str, Any] = json.loads(
        (out_dir / "case.json").read_text(encoding="utf-8")
    )
    return data


@pytest.mark.integration
def test_travel_time_table_fills_turbine_outlet(tmp_path: Path) -> None:
    base = _convert(tmp_path / "base")
    table = tmp_path / "tt.csv"
    with open(table, "w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(["element", "link", "travel_time_h", "topology"])
        writer.writerow(["LakeA", "turbined", "2.5", "plp"])
        writer.writerow(["NOT_A_PLANT", "spill", "1", "plp"])
    with_tt = _convert(tmp_path / "tt", table)

    turbines = {t["name"]: t for t in with_tt["system"]["turbine_array"]}
    assert turbines["LakeA"]["travel_time"] == 2.5
    assert turbines["LakeA"]["travel_mode"] == "lag"
    # Only the travel-time fields differ: no element is created.
    for t in with_tt["system"]["turbine_array"]:
        t.pop("travel_time", None)
        t.pop("travel_mode", None)
    for key in ("turbine_array", "waterway_array", "reservoir_array"):
        assert with_tt["system"].get(key) == base["system"].get(key)
    for t in base["system"]["turbine_array"]:
        assert "travel_time" not in t
