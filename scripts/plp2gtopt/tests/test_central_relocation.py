# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of ``--relocate-centrals`` / ``--fix-battery-*``."""

from __future__ import annotations

import argparse
import copy
import csv
import json
import logging
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from ..central_relocation import (
    CONFIDENCE_LEVELS,
    DEFAULT_RELOCATION_TABLE,
    REPORT_NAME,
    RelocationError,
    apply_central_relocation,
    load_relocation_table,
    relocation_enabled,
    resolve_relocation_table,
)
from ..main import build_options, make_parser

_CLEAN = {
    "relocate_centrals": "none",
    "fix_battery_bus": "cnfce",
    "fix_battery_charge": "on",
}
_OFF = {
    "relocate_centrals": "none",
    "fix_battery_bus": "cenbat",
    "fix_battery_charge": "off",
}
_HEADER = ["central", "from_bar", "to_bar", "reason", "source", "confidence"]


def _parsed() -> dict[str, Any]:
    """Five bars; a plant + co-located battery, crossed and split batteries."""
    buses = [{"number": i, "name": f"B{i}"} for i in range(1, 6)]
    centrals = [
        {"name": "PV", "number": 1, "type": "termica", "pmax": 10.0, "bus": 1},
        {"name": "BAT_PV", "number": 2, "type": "bateria", "pmax": 5.0, "bus": 1},
        {"name": "BAT_PV_LOAD", "number": 3, "type": "termica", "pmax": 0.0, "bus": 1},
        {"name": "A", "number": 4, "type": "termica", "pmax": 7.0, "bus": 2},
        {"name": "B", "number": 5, "type": "termica", "pmax": 8.0, "bus": 3},
        {"name": "BAT_A", "number": 6, "type": "bateria", "pmax": 2.0, "bus": 2},
        {"name": "BAT_B", "number": 7, "type": "bateria", "pmax": 3.0, "bus": 3},
        # plpcnfce says B4, plpcenbat says B5
        {"name": "BAT_X", "number": 8, "type": "bateria", "pmax": 50.0, "bus": 4},
        {"name": "BAT_X_LOAD", "number": 9, "type": "termica", "pmax": 0.0, "bus": 4},
        {"name": "HYDRO", "number": 10, "type": "pasada", "pmax": 20.0, "bus": 2},
    ]
    batteries = [
        {"name": "BAT_PV", "bus": 1, "injections": [{"name": "PV", "fpc": 0.9}]},
        {"name": "BAT_A", "bus": 2, "injections": [{"name": "B", "fpc": 0.91}]},
        {"name": "BAT_B", "bus": 3, "injections": [{"name": "A", "fpc": 0.92}]},
        {
            "name": "BAT_X",
            "bus": 5,
            "injections": [{"name": "BAT_X_LOAD", "fpc": 0.95}],
        },
    ]
    return {
        "bus_parser": SimpleNamespace(buses=buses),
        "central_parser": SimpleNamespace(centrals=centrals),
        "battery_parser": SimpleNamespace(batteries=batteries),
    }


def _bus(parsed: dict[str, Any], name: str) -> int:
    cenbat = parsed.get("battery_parser")
    for item in getattr(cenbat, "batteries", []):
        if item["name"] == name:
            return int(item["bus"])
    for central in parsed["central_parser"].centrals:
        if central["name"] == name:
            return int(central["bus"])
    raise KeyError(name)


def _table(
    tmp_path: Path, rows: list[list[str]], extra: list[str] | None = None
) -> Path:
    path = tmp_path / "reloc.csv"
    with open(path, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(_HEADER + (extra or []))
        writer.writerows(rows)
    return path


def _row(central: str, frm: str, to: str, conf: str = "high") -> list[str]:
    return [central, frm, to, "wrong_area", "https://example.org/src", conf]


# --- table loading -------------------------------------------------------


def test_shipped_table_is_valid() -> None:
    """The bundled table loads; every high row cites a URL."""
    rows = load_relocation_table(DEFAULT_RELOCATION_TABLE)
    assert rows
    assert {r.confidence for r in rows} <= set(CONFIDENCE_LEVELS)
    high = [r for r in rows if r.confidence == "high"]
    assert len(high) == 18
    for row in high:
        assert "https://" in row.source, row.central
    names = {r.central for r in high}
    assert {"BAT_ARENA", "BAT_LAS_SALINAS_FV", "BAT_MONZA_FV"} <= names
    # issue caveat: possible homonyms never high
    assert "EL_SAUCE_FV" not in names


def test_load_filters_source_format(tmp_path: Path) -> None:
    path = _table(
        tmp_path,
        [
            _row("PV", "B1", "B2") + ["plp"],
            _row("A", "B2", "B3") + [""],
            _row("PX", "B2", "B3") + ["plexos"],
        ],
        extra=["source_format"],
    )
    assert [r.central for r in load_relocation_table(path)] == ["PV", "A"]


@pytest.mark.parametrize(
    ("rows", "header", "match"),
    [
        ([_row("PV", "B1", "B2", "sure")], _HEADER, "confidence"),
        ([_row("PV", "B1", "B2"), _row("PV", "B1", "B3")], _HEADER, "twice"),
        ([_row("", "B1", "B2")], _HEADER, "empty"),
        ([["PV", "B1", "B2"]], ["central", "from_bar", "to_bar"], "missing column"),
    ],
)
def test_load_rejects_bad_tables(
    tmp_path: Path, rows: list[list[str]], header: list[str], match: str
) -> None:
    path = tmp_path / "bad.csv"
    with open(path, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)
    with pytest.raises(RelocationError, match=match):
        load_relocation_table(path)


def test_load_missing_file(tmp_path: Path) -> None:
    with pytest.raises(RelocationError, match="not found"):
        load_relocation_table(tmp_path / "nope.csv")


def test_resolve_table_spec(tmp_path: Path) -> None:
    assert resolve_relocation_table("default") == DEFAULT_RELOCATION_TABLE
    assert resolve_relocation_table(None) == DEFAULT_RELOCATION_TABLE
    assert resolve_relocation_table("none") is None
    assert resolve_relocation_table("OFF") is None
    assert resolve_relocation_table(str(tmp_path / "t.csv")) == tmp_path / "t.csv"


# --- legacy / all off ----------------------------------------------------


def test_all_off_changes_nothing(tmp_path: Path) -> None:
    """--legacy-profile cen values: no change, no report file."""
    parsed = _parsed()
    before = copy.deepcopy(
        (parsed["central_parser"].centrals, parsed["battery_parser"].batteries)
    )
    assert not relocation_enabled(_OFF)
    assert not relocation_enabled({})
    assert apply_central_relocation(parsed, {**_OFF, "output_dir": tmp_path}) is None
    after = (parsed["central_parser"].centrals, parsed["battery_parser"].batteries)
    assert after == before
    assert not (tmp_path / REPORT_NAME).exists()


# --- battery fixes -------------------------------------------------------


def test_fix_battery_bus_takes_cnfce(caplog: pytest.LogCaptureFixture) -> None:
    parsed = _parsed()
    with caplog.at_level(logging.WARNING):
        report = apply_central_relocation(parsed, _CLEAN)
    assert report is not None
    assert _bus(parsed, "BAT_X") == 4
    assert report["summary"]["battery_bus_defect"] == {"count": 1, "mw": 50.0}
    assert "BAT_X moved B5 -> B4" in caplog.text


def test_fix_battery_bus_cenbat_keeps_plp() -> None:
    parsed = _parsed()
    apply_central_relocation(parsed, {**_CLEAN, "fix_battery_bus": "cenbat"})
    assert _bus(parsed, "BAT_X") == 5


def test_fix_battery_charge_swaps_crossed(caplog: pytest.LogCaptureFixture) -> None:
    parsed = _parsed()
    with caplog.at_level(logging.WARNING):
        report = apply_central_relocation(parsed, _CLEAN)
    assert report is not None
    inj = {b["name"]: b["injections"][0] for b in parsed["battery_parser"].batteries}
    assert inj["BAT_A"]["name"] == "A"
    assert inj["BAT_B"]["name"] == "B"
    # each battery keeps its own charge factor
    assert inj["BAT_A"]["fpc"] == pytest.approx(0.91)
    assert {s["battery"] for s in report["charge_swaps"]} == {"BAT_A", "BAT_B"}
    assert "BAT_A now charges from A" in caplog.text
    # the uncrossed ones are left alone
    assert inj["BAT_PV"]["name"] == "PV"


def test_fix_battery_charge_ignores_one_way_mismatch() -> None:
    parsed = _parsed()
    parsed["battery_parser"].batteries[2]["injections"][0]["name"] = "PV"
    report = apply_central_relocation(parsed, _CLEAN)
    assert report is not None
    assert isinstance(report["charge_swaps"], list) and not report["charge_swaps"]


# --- table application ---------------------------------------------------


def test_apply_moves_central(tmp_path: Path) -> None:
    parsed = _parsed()
    table = _table(tmp_path, [_row("HYDRO", "B2", "B5")])
    report = apply_central_relocation(
        parsed, {**_OFF, "relocate_centrals": str(table), "output_dir": tmp_path}
    )
    assert report is not None
    assert _bus(parsed, "HYDRO") == 5
    assert report["summary"] == {"wrong_area": {"count": 1, "mw": 20.0}}
    on_disk = json.loads((tmp_path / REPORT_NAME).read_text(encoding="utf-8"))
    assert on_disk["moves"][0]["central"] == "HYDRO"
    assert on_disk["moves"][0]["source"] == "https://example.org/src"


def test_battery_moves_with_charge_and_load(tmp_path: Path) -> None:
    parsed = _parsed()
    table = _table(tmp_path, [_row("BAT_PV", "B1", "B4")])
    report = apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})
    assert report is not None
    assert _bus(parsed, "BAT_PV") == 4
    assert _bus(parsed, "BAT_PV_LOAD") == 4
    assert _bus(parsed, "PV") == 4
    followers = {m["central"] for m in report["moves"] if m.get("follows")}
    assert followers == {"BAT_PV_LOAD", "PV"}
    # the summary counts the primary move only
    assert report["summary"]["wrong_area"]["count"] == 1


def test_plant_moves_with_colocated_battery(tmp_path: Path) -> None:
    parsed = _parsed()
    table = _table(tmp_path, [_row("PV", "B1", "B3")])
    apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})
    assert _bus(parsed, "PV") == 3
    assert _bus(parsed, "BAT_PV") == 3


def test_charge_plant_on_other_bar_stays(tmp_path: Path) -> None:
    """Only followers on from_bar move."""
    parsed = _parsed()
    table = _table(tmp_path, [_row("BAT_A", "B2", "B4")])
    apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})
    assert _bus(parsed, "BAT_A") == 4
    assert _bus(parsed, "B") == 3  # its (crossed) charge plant elsewhere


def test_stale_row_ignored_with_warning(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    parsed = _parsed()
    table = _table(tmp_path, [_row("HYDRO", "B3", "B5")])
    with caplog.at_level(logging.WARNING):
        report = apply_central_relocation(
            parsed, {**_OFF, "relocate_centrals": str(table)}
        )
    assert report is not None
    assert _bus(parsed, "HYDRO") == 2
    assert report["stale"] == [{"row": "HYDRO: B3 -> B5", "plp_bar": "B2"}]
    assert "stale row HYDRO: B3 -> B5 ignored" in caplog.text


def test_missing_target_is_error(tmp_path: Path) -> None:
    parsed = _parsed()
    table = _table(tmp_path, [_row("HYDRO", "B2", "NOWHERE")])
    with pytest.raises(RelocationError, match="NOWHERE"):
        apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})


def test_missing_target_of_stale_row_is_not_error(tmp_path: Path) -> None:
    parsed = _parsed()
    table = _table(
        tmp_path, [_row("HYDRO", "B3", "NOWHERE"), _row("GONE", "B1", "NOWHERE")]
    )
    report = apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})
    assert report is not None
    assert report["not_in_case"] == ["GONE: B1 -> NOWHERE"]


def test_confidence_filter(tmp_path: Path) -> None:
    rows = [_row("HYDRO", "B2", "B5", "medium"), _row("A", "B2", "B1", "low")]
    table = _table(tmp_path, rows)
    parsed = _parsed()
    report = apply_central_relocation(parsed, {**_OFF, "relocate_centrals": str(table)})
    assert report is not None
    assert _bus(parsed, "HYDRO") == 2
    assert len(report["below_confidence"]) == 2
    parsed = _parsed()
    apply_central_relocation(
        parsed,
        {
            **_OFF,
            "relocate_centrals": str(table),
            "relocate_min_confidence": "medium",
        },
    )
    assert _bus(parsed, "HYDRO") == 5
    assert _bus(parsed, "A") == 2


def test_idempotent(tmp_path: Path) -> None:
    table = _table(tmp_path, [_row("HYDRO", "B2", "B5"), _row("BAT_X", "B5", "B4")])
    options = {**_CLEAN, "relocate_centrals": str(table)}
    parsed = _parsed()
    first = apply_central_relocation(parsed, options)
    snapshot = copy.deepcopy(
        (parsed["central_parser"].centrals, parsed["battery_parser"].batteries)
    )
    second = apply_central_relocation(parsed, options)
    assert first is not None and second is not None
    assert second["moves"] == [] and second["charge_swaps"] == []
    assert set(second["already_applied"]) == {
        "HYDRO: B2 -> B5",
        "BAT_X: B5 -> B4",
    }
    after = (parsed["central_parser"].centrals, parsed["battery_parser"].batteries)
    assert after == snapshot


@pytest.mark.parametrize(
    ("key", "value"),
    [
        ("fix_battery_bus", "both"),
        ("fix_battery_charge", "maybe"),
        ("relocate_min_confidence", "certain"),
    ],
)
def test_bad_modes_rejected(key: str, value: str) -> None:
    with pytest.raises(RelocationError):
        apply_central_relocation(_parsed(), {**_CLEAN, key: value})


def test_ess_case_without_cenbat(tmp_path: Path) -> None:
    """No plpcenbat: the battery bar is the plpcnfce one."""
    parsed = _parsed()
    del parsed["battery_parser"]
    table = _table(tmp_path, [_row("BAT_X", "B4", "B1")])
    apply_central_relocation(parsed, {**_CLEAN, "relocate_centrals": str(table)})
    assert _bus(parsed, "BAT_X") == 1
    assert _bus(parsed, "BAT_X_LOAD") == 1


# --- CLI -----------------------------------------------------------------


def _opts(
    argv: list[str], tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> dict[str, Any]:
    full = ["-i", str(tmp_path), "-o", str(tmp_path / "out"), *argv]
    # apply_legacy_profile reads sys.argv to see which flags were typed.
    monkeypatch.setattr("sys.argv", ["plp2gtopt", *full])
    args: argparse.Namespace = make_parser().parse_args(full)
    return build_options(args)


def test_cli_clean_defaults(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    opts = _opts([], tmp_path, monkeypatch)
    assert opts["relocate_centrals"] == "default"
    assert opts["relocate_min_confidence"] == "high"
    assert opts["fix_battery_bus"] == "cnfce"
    assert opts["fix_battery_charge"] == "on"


def test_cli_legacy_cen_turns_everything_off(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    opts = _opts(["--legacy-profile", "cen"], tmp_path, monkeypatch)
    assert opts["relocate_centrals"] == "none"
    assert opts["fix_battery_bus"] == "cenbat"
    assert opts["fix_battery_charge"] == "off"
    assert not relocation_enabled(opts)


def test_cli_explicit_flag_beats_legacy(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    opts = _opts(
        ["--legacy-profile", "cen", "--fix-battery-bus", "cnfce"],
        tmp_path,
        monkeypatch,
    )
    assert opts["fix_battery_bus"] == "cnfce"
    assert opts["relocate_centrals"] == "none"
