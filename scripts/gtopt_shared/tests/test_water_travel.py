# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the water travel-time table helper."""

from __future__ import annotations

import copy
import csv
import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.water_travel import (
    TravelTimeEntry,
    apply_travel_time_table,
    load_travel_time_table,
)

_HEADER = [
    "basin",
    "element",
    "link",
    "travel_time_h",
    "travel_mode",
    "travel_buffers",
    "initial_transit_flow_m3s",
    "topology",
]


def _write_csv(path: Path, header: list[str], rows: list[list[Any]]) -> Path:
    with open(path, "w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)
    return path


def _planning() -> dict[str, Any]:
    return {
        "system": {
            "waterway_array": [
                {"uid": 1, "name": "RUCUE_gen_43_44", "junction_a": "A"},
                {"uid": 2, "name": "RUCUE_ver_43_46", "junction_a": "A"},
                {"uid": 3, "name": "filt_ELTORO_37_38", "junction_a": "E"},
                {
                    "uid": 4,
                    "name": "OLD",
                    "junction_a": "A",
                    "travel_time": 9.0,
                    "travel_mode": "lag",
                },
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "QUILLECO",
                    "junction_a": "QUILLECO",
                    "junction_b": "TUCAPEL",
                },
                {"uid": 2, "name": "SEA_PLANT", "junction_a": "SEA_PLANT"},
                {"uid": 3, "name": "RUCUE", "waterway": 1},
                {"uid": 4, "name": "GHOST", "waterway": "NOPE"},
            ],
            "reservoir_array": [
                {"uid": 1, "name": "PANGUE", "spill_junction": "ANGOSTURA"},
                {"uid": 2, "name": "RALCO"},
            ],
            "flow_right_array": [{"uid": 1, "name": "RIEGO", "junction_b": "X"}],
        }
    }


def _by_name(planning: dict[str, Any], array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in planning["system"][array]}


def test_load_and_apply_every_link_kind(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    csv_path = _write_csv(
        tmp_path / "tt.csv",
        _HEADER,
        [
            ["Laja", "QUILLECO", "turbined", "0.5", "", "", "", "plp"],
            ["Laja", "RUCUE", "turbined", "1.5", "", "", "80", "plp"],
            ["Laja", "RUCUE", "spill", "13", "buffer", "2", "", "proposed_fix"],
            ["Biobio", "PANGUE", "spill", "3", "", "", "0", "plp"],
            ["Laja", "ELTORO", "filtration", "1", "", "", "", "plp"],
            ["Laja", "OLD", "", "0", "", "", "", "plp"],
            ["Maule", "RIEGO", "flow_right", "4.5", "", "", "", "plp"],
            ["Laja", "SEA_PLANT", "turbined", "1", "", "", "", "plp"],
            ["Laja", "GHOST", "turbined", "1", "", "", "", "plp"],
            ["Laja", "RALCO", "spill", "1", "", "", "", "plp"],
            ["Laja", "NOBODY", "filtration", "1", "", "", "", "plp"],
            ["Laja", "MISSING", "waterway", "1", "", "", "", "plp"],
            ["Laja", "MISSING", "flow_right", "1", "", "", "", "plp"],
            ["Laja", "MISSING", "turbined", "1", "", "", "", "plp"],
            ["Laja", "", "", "1", "", "", "", "plp"],
            ["Laja", "NO_TAU", "", "", "", "", "", "plp"],
        ],
    )
    table = load_travel_time_table(csv_path)
    assert table[("turbined", "RUCUE")] == TravelTimeEntry(
        travel_time=1.5, initial_transit_flow=80.0
    )
    assert ("waterway", "NO_TAU") not in table

    planning = _planning()
    with caplog.at_level(logging.WARNING):
        unmatched = apply_travel_time_table(planning, table)
    assert sorted(unmatched) == [
        "filtration:NOBODY",
        "flow_right:MISSING",
        "spill:RALCO",
        "turbined:GHOST",
        "turbined:MISSING",
        "turbined:SEA_PLANT",
        "waterway:MISSING",
    ]
    assert "turbined:SEA_PLANT" in caplog.text

    tur = _by_name(planning, "turbine_array")
    assert tur["QUILLECO"]["travel_time"] == 0.5
    assert tur["QUILLECO"]["travel_mode"] == "lag"
    assert "travel_time" not in tur["RUCUE"]  # on a waterway: the waterway
    ww = _by_name(planning, "waterway_array")
    assert ww["RUCUE_gen_43_44"]["travel_time"] == 1.5
    assert ww["RUCUE_gen_43_44"]["initial_transit_flow"] == 80.0
    assert ww["RUCUE_ver_43_46"]["travel_mode"] == "buffer"
    assert ww["RUCUE_ver_43_46"]["travel_buffers"] == 2
    # Seepage has no travel lag, ever: the 1 h filtration row is ignored.
    assert "travel_time" not in ww["filt_ELTORO_37_38"]
    assert "travel_mode" not in ww["filt_ELTORO_37_38"]
    assert "travel_time" not in ww["OLD"] and "travel_mode" not in ww["OLD"]
    rsv = _by_name(planning, "reservoir_array")
    assert rsv["PANGUE"]["spill_travel_time"] == 3.0
    assert rsv["PANGUE"]["spill_travel_mode"] == "lag"
    assert rsv["PANGUE"]["spill_initial_transit_flow"] == 0.0
    assert "travel_time" not in rsv["PANGUE"]
    assert _by_name(planning, "flow_right_array")["RIEGO"]["travel_time"] == 4.5


def test_seepage_waterways_never_carry_a_travel_time(
    caplog: pytest.LogCaptureFixture,
) -> None:
    """Every seepage waterway (``filt_*`` / ``FILT_*`` name, or referenced by
    reservoir_seepage_array) loses any travel field, whatever the row kind."""
    planning: dict[str, Any] = {
        "system": {
            "waterway_array": [
                {"uid": 1, "name": "filt_ELTORO_37_38", "travel_time": 2.0},
                {"uid": 2, "name": "FILT_CIPRESES_gen_7_8"},
                {"uid": 3, "name": "LAJA_SEEP"},
                {"uid": 4, "name": "RIVER"},
            ],
            "reservoir_seepage_array": [{"name": "s", "waterway": "LAJA_SEEP"}],
        }
    }
    table = {
        ("filtration", "ELTORO"): TravelTimeEntry(travel_time=1.0),
        ("waterway", "FILT_CIPRESES_gen_7_8"): TravelTimeEntry(travel_time=3.0),
        ("waterway", "LAJA_SEEP"): TravelTimeEntry(travel_time=0.5),
        ("waterway", "RIVER"): TravelTimeEntry(travel_time=1.5),
    }
    with caplog.at_level(logging.WARNING):
        assert not apply_travel_time_table(planning, table)
    ww = _by_name(planning, "waterway_array")
    for name in ("filt_ELTORO_37_38", "FILT_CIPRESES_gen_7_8", "LAJA_SEEP"):
        assert not any(k.startswith(("travel_", "initial_transit")) for k in ww[name])
    assert ww["RIVER"]["travel_time"] == 1.5
    assert "seepage has no travel lag" in caplog.text


def test_no_table_rows_leave_planning_unchanged() -> None:
    planning = _planning()
    before = copy.deepcopy(planning)
    assert not apply_travel_time_table(planning, {})
    assert planning == before


def test_mode_none_clears_and_empty_planning() -> None:
    table = {("waterway", "A"): TravelTimeEntry(travel_time=2.0, travel_mode="none")}
    planning: dict[str, Any] = {
        "system": {"waterway_array": [{"name": "A", "travel_time": 1.0}]}
    }
    assert not apply_travel_time_table(planning, table)
    assert "travel_time" not in planning["system"]["waterway_array"][0]
    assert apply_travel_time_table({}, table) == ["waterway:A"]


def test_missing_columns(tmp_path: Path) -> None:
    csv_path = _write_csv(tmp_path / "bad.csv", ["name", "tau"], [["A", "1"]])
    with pytest.raises(ValueError, match="missing column"):
        load_travel_time_table(csv_path)


@pytest.mark.parametrize(
    "row",
    [
        ["A", "-1", "lag", ""],
        ["A", "1", "muskingum", ""],
        ["A", "1", "lag", "pump"],
    ],
)
def test_bad_rows(tmp_path: Path, row: list[str]) -> None:
    csv_path = _write_csv(
        tmp_path / "bad.csv",
        ["element", "travel_time_h", "travel_mode", "link"],
        [row],
    )
    with pytest.raises(ValueError, match="bad travel_time_h"):
        load_travel_time_table(csv_path)


def test_proposed_fix_rows_only_with_override(tmp_path: Path) -> None:
    """``proposed_fix`` rows name links that exist only after a topology
    override: ``include_proposed=False`` skips them."""
    csv_path = _write_csv(
        tmp_path / "tt.csv",
        _HEADER,
        [
            ["Laja", "RUCUE", "turbined", "1.5", "", "", "", "plp"],
            ["Biobio", "PEUCHEN", "turbined", "1.5", "", "", "", "proposed_fix"],
        ],
    )
    assert set(load_travel_time_table(csv_path)) == {
        ("turbined", "RUCUE"),
        ("turbined", "PEUCHEN"),
    }
    assert set(load_travel_time_table(csv_path, include_proposed=False)) == {
        ("turbined", "RUCUE"),
    }
