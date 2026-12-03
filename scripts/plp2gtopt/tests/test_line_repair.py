# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`plp2gtopt.line_repair` (--line-override, --trafo-rating-repair)."""

from __future__ import annotations

import argparse
import logging
from pathlib import Path
from typing import Any

import pytest

from .. import line_repair as lr
from ..main import build_options, make_parser
from ..line_parser import LineParser
from ..gtopt_writer import GTOptWriter

# Santiago-like pocket: a stiff 220/110 kV element (12.667 Ω @ 220 kV,
# x = 2.617e-4 Ω/kV²) rated 114 MW (x_pu 0.030) in parallel with a
# softer 800 MW transformer (x_pu 0.33).  Synthetic numbers.
_X_BAD = 12.667
_XEFF_BAD = _X_BAD / 220.0**2


def _lines() -> list[dict[str, Any]]:
    return [
        {
            "number": 1,
            "operational": 1,
            "num_sections": 3,
            "mod_perdidas": True,
            "name": "A220->B110",
            "bus_a": 1,
            "bus_b": 2,
            "voltage": 220.0,
            "r": 0.121,
            "x": _X_BAD,
            "tmax_ab": 114.0,
            "tmax_ba": 114.0,
        },
        {
            "number": 2,
            "operational": 1,
            "num_sections": 3,
            "mod_perdidas": True,
            "name": "A220->C110",
            "bus_a": 1,
            "bus_b": 3,
            "voltage": 220.0,
            "r": 0.033,
            "x": 19.694,
            "tmax_ab": 800.0,
            "tmax_ba": 800.0,
        },
        {
            "number": 3,
            "operational": 1,
            "num_sections": 3,
            "mod_perdidas": True,
            "name": "B110->C110",
            "bus_a": 2,
            "bus_b": 3,
            "voltage": 110.0,
            "r": 0.038,
            "x": 0.175,
            "tmax_ab": 700.0,
            "tmax_ba": 700.0,
        },
        {
            "number": 4,
            "operational": 1,
            "num_sections": 3,
            "mod_perdidas": True,
            "name": "A220->D110",
            "bus_a": 1,
            "bus_b": 4,
            "voltage": 220.0,
            "r": 0.0,
            "x": 0.1,
            "tmax_ab": 9999.0,
            "tmax_ba": 9999.0,
        },
        {
            "number": 5,
            "operational": 1,
            "num_sections": 3,
            "mod_perdidas": True,
            "name": "A220->E110DC",
            "bus_a": 1,
            "bus_b": 5,
            "voltage": 220.0,
            "r": 0.1,
            "x": 1.0,
            "tmax_ab": 300.0,
            "tmax_ba": 300.0,
            "hvdc": True,
        },
    ]


def _buses() -> dict[int, dict[str, Any]]:
    kv = {1: 220.0, 2: 110.0, 3: 110.0, 4: 110.0, 5: 110.0}
    return {n: {"number": n, "name": f"N{n}", "voltage": v} for n, v in kv.items()}


# --------------------------------------------------------------------------
# parsing
# --------------------------------------------------------------------------


def test_parse_inline_single_and_multi_field() -> None:
    got = lr.parse_line_overrides(
        ["A220->B110:tmax=400", "A220->C110:x=6.316,r=0.629", "A220->B110:x=14.2"]
    )
    assert got == {
        "A220->B110": {"tmax": 400.0, "x": 14.2},
        "A220->C110": {"x": 6.316, "r": 0.629},
    }


@pytest.mark.parametrize(
    "spec",
    [
        "no-colon",
        ":tmax=1",
        "L:",
        "L:tmax",
        "L:bogus=1",
        "L:tmax=abc",
        "L:tmax=-1",
        "L:x=0",
        "L:voltage=0",
    ],
)
def test_parse_inline_rejects(spec: str) -> None:
    with pytest.raises(ValueError):
        lr.parse_line_overrides([spec])
    with pytest.raises(argparse.ArgumentTypeError):
        lr.line_override_type(spec)


def test_line_override_type_accepts_valid() -> None:
    assert lr.line_override_type("L:tmax=0") == "L:tmax=0"


def test_parse_csv(tmp_path: Path) -> None:
    path = tmp_path / "ov.csv"
    path.write_text(
        "# corrections from a newer base\n"
        "name,tmax_ab,tmax_ba,x,r,voltage\n"
        "A220->B110,400,400,,,\n"
        ",1,1,,,\n"
        "A220->C110,,,6.316,,\n"
        "A220->D110,,,,,\n",
        encoding="utf-8",
    )
    got = lr.parse_line_overrides([str(path)])
    assert got == {
        "A220->B110": {"tmax_ab": 400.0, "tmax_ba": 400.0},
        "A220->C110": {"x": 6.316},
    }


def test_parse_csv_errors(tmp_path: Path) -> None:
    nameless = tmp_path / "a.csv"
    nameless.write_text("line,tmax\nL,1\n", encoding="utf-8")
    with pytest.raises(ValueError, match="'name' column"):
        lr.parse_line_overrides([str(nameless)])
    empty = tmp_path / "b.csv"
    empty.write_text("", encoding="utf-8")
    with pytest.raises(ValueError, match="'name' column"):
        lr.parse_line_overrides([str(empty)])
    bad = tmp_path / "c.csv"
    bad.write_text("name,tmax\nL,abc\n", encoding="utf-8")
    with pytest.raises(ValueError, match=r"c\.csv:2"):
        lr.parse_line_overrides([str(bad)])


# --------------------------------------------------------------------------
# apply_line_overrides
# --------------------------------------------------------------------------


def test_apply_overrides_tmax_both_directions_and_fields() -> None:
    lines = _lines()
    changed = lr.apply_line_overrides(
        lines,
        {
            "A220->B110": {"tmax": 400.0},
            "A220->C110": {"x": 6.316, "tmax_ba": 500.0, "voltage": 230.0},
        },
    )
    assert changed == ["A220->B110", "A220->C110"]
    assert (lines[0]["tmax_ab"], lines[0]["tmax_ba"]) == (400.0, 400.0)
    assert lines[0]["x"] == _X_BAD  # untouched field kept
    assert lines[1]["x"] == 6.316
    assert (lines[1]["tmax_ab"], lines[1]["tmax_ba"]) == (800.0, 500.0)
    assert lines[1]["voltage"] == 230.0


def test_apply_overrides_unknown_name_is_error() -> None:
    lines = _lines()
    with pytest.raises(ValueError, match="Nope"):
        lr.apply_line_overrides(lines, {"Nope": {"tmax": 1.0}})
    assert lines[0]["tmax_ab"] == 114.0  # nothing applied


# --------------------------------------------------------------------------
# transformer detection / x_pu / repair
# --------------------------------------------------------------------------


def test_is_transformer_and_xpu() -> None:
    lines, buses = _lines(), _buses()
    assert lr.is_transformer(lines[0], buses)
    assert not lr.is_transformer(lines[2], buses)
    # A bus with no / placeholder voltage never makes a transformer.
    assert not lr.is_transformer({"bus_a": 1, "bus_b": 9}, buses)
    assert not lr.is_transformer(
        {"bus_a": 1, "bus_b": 6}, {**buses, 6: {"voltage": 1.0}}
    )
    assert lr.transformer_xpu(lines[0]) == pytest.approx(_XEFF_BAD * 114.0)
    assert lr.transformer_xpu(lines[3]) is None  # 9999 placeholder
    assert lr.transformer_xpu(lines[4]) is None  # HVDC
    assert lr.transformer_xpu({"x": 1.0, "voltage": 220.0}) is None  # unrated
    assert lr.transformer_xpu({"x": 0.0, "voltage": 220.0, "tmax_ab": 1}) is None


def test_repair_raises_only_understated_transformer(
    caplog: pytest.LogCaptureFixture,
) -> None:
    lines, buses = _lines(), _buses()
    with caplog.at_level(logging.WARNING):
        repairs = lr.repair_transformer_ratings(lines, buses)
    assert [r.name for r in repairs] == ["A220->B110"]
    rep = repairs[0]
    assert rep.old_tmax == 114.0
    assert rep.xpu == pytest.approx(_XEFF_BAD * 114.0)
    assert rep.new_tmax == pytest.approx(0.10 / _XEFF_BAD)  # ~382 MW
    assert lines[0]["tmax_ab"] == pytest.approx(rep.new_tmax)
    assert lines[0]["tmax_ba"] == pytest.approx(rep.new_tmax)
    assert lines[0]["x"] == _X_BAD  # reactance kept: same loop-flow split
    assert lines[1]["tmax_ab"] == 800.0  # x_pu 0.33: untouched
    assert lines[2]["tmax_ab"] == 700.0  # not a transformer
    assert lines[3]["tmax_ab"] == 9999.0  # placeholder
    assert "trafo rating repair: A220->B110" in caplog.text


def test_repair_asymmetric_rating_uses_larger_direction() -> None:
    lines, buses = _lines(), _buses()
    lines[0]["tmax_ba"] = 50.0  # x_pu judged on max(tmax_ab, tmax_ba)
    repairs = lr.repair_transformer_ratings(lines, buses)
    assert repairs[0].old_tmax == 114.0
    assert lines[0]["tmax_ab"] == pytest.approx(0.10 / _XEFF_BAD)
    assert lines[0]["tmax_ba"] == pytest.approx(0.10 / _XEFF_BAD)


def test_repair_custom_thresholds_and_validation() -> None:
    lines, buses = _lines(), _buses()
    assert not lr.repair_transformer_ratings(lines, buses, xpu_min=0.02)
    repairs = lr.repair_transformer_ratings(lines, buses, xpu_min=0.05, xpu_target=0.12)
    assert repairs[0].new_tmax == pytest.approx(0.12 / _XEFF_BAD)
    with pytest.raises(ValueError):
        lr.repair_transformer_ratings(lines, buses, xpu_min=0.2, xpu_target=0.1)
    with pytest.raises(ValueError):
        lr.repair_transformer_ratings(lines, buses, xpu_min=0.0)


def test_apply_line_repairs_dispatch() -> None:
    buses = list(_buses().values())
    # Default options: nothing changes (old behaviour).
    lines = _lines()
    summary = lr.apply_line_repairs(lines, buses, {})
    assert summary == {"overridden": [], "trafo_raised": []}
    assert lines == _lines()
    # Override first; the auto repair then finds the element consistent.
    lines = _lines()
    summary = lr.apply_line_repairs(
        lines,
        buses,
        {
            "line_overrides": {"A220->B110": {"tmax": 400.0}},
            "trafo_rating_repair": "raise",
        },
    )
    assert summary["overridden"] == ["A220->B110"]
    assert not summary["trafo_raised"]
    assert lines[0]["tmax_ab"] == 400.0
    # Auto repair alone, with option-supplied thresholds.
    lines = _lines()
    summary = lr.apply_line_repairs(
        lines,
        buses,
        {
            "trafo_rating_repair": "raise",
            "trafo_xpu_min": 0.05,
            "trafo_xpu_target": 0.12,
        },
    )
    assert [r.name for r in summary["trafo_raised"]] == ["A220->B110"]
    assert lines[0]["tmax_ab"] == pytest.approx(0.12 / _XEFF_BAD)


# --------------------------------------------------------------------------
# CLI plumbing and writer integration
# --------------------------------------------------------------------------


def test_cli_options_default_and_set(tmp_path: Path) -> None:
    parser = make_parser()
    args = parser.parse_args(["-i", str(tmp_path), "-o", str(tmp_path / "o")])
    opts = build_options(args)
    assert opts["trafo_rating_repair"] == "off"
    assert "line_overrides" not in opts
    args = parser.parse_args(
        [
            "-i",
            str(tmp_path),
            "-o",
            str(tmp_path / "o"),
            "--line-override",
            "A220->B110:tmax=400",
            "--line-override",
            "A220->C110:x=6.3",
            "--trafo-rating-repair",
            "raise",
            "--trafo-xpu-min",
            "0.04",
            "--trafo-xpu-target",
            "0.11",
        ]
    )
    opts = build_options(args)
    assert opts["line_overrides"] == {
        "A220->B110": {"tmax": 400.0},
        "A220->C110": {"x": 6.3},
    }
    assert opts["trafo_rating_repair"] == "raise"
    assert opts["trafo_xpu_min"] == 0.04
    assert opts["trafo_xpu_target"] == 0.11


def test_cli_rejects_bad_override(tmp_path: Path) -> None:
    with pytest.raises(SystemExit):
        make_parser().parse_args(["-i", str(tmp_path), "--line-override", "L:bogus=1"])


class _Store:
    loss_allocation_mode = "split"
    loss_modeling_enabled = True

    def __init__(self, items: list[dict[str, Any]]) -> None:
        self.items = items

    def get_all(self) -> list[dict[str, Any]]:
        return self.items


class _FakeParser:
    def __init__(self, lines: Any, buses: Any) -> None:
        self.parsed_data = {"line_parser": lines, "bus_parser": buses}


def _writer(lines: Any, buses: Any) -> GTOptWriter:
    writer = GTOptWriter.__new__(GTOptWriter)
    writer.parser = _FakeParser(lines, buses)
    writer.planning = {"system": {}}
    return writer


def test_process_lines_applies_repairs(tmp_path: Path) -> None:
    store = _Store(_lines()[:3])
    buses = _Store(list(_buses().values()))
    writer = _writer(store, buses)
    writer.process_lines(
        {
            "output_dir": tmp_path,
            "line_overrides": {"A220->C110": {"x": 6.316}},
            "trafo_rating_repair": "raise",
        }
    )
    by_name = {ln["name"]: ln for ln in writer.planning["system"]["line_array"]}
    assert by_name["A220->B110"]["tmax_ab"] == pytest.approx(0.10 / _XEFF_BAD)
    assert by_name["A220->C110"]["reactance"] == 6.316


def test_process_lines_default_is_unchanged(tmp_path: Path) -> None:
    writer = _writer(_Store(_lines()[:3]), None)
    writer.process_lines({"output_dir": tmp_path, "trafo_rating_repair": "off"})
    by_name = {ln["name"]: ln for ln in writer.planning["system"]["line_array"]}
    assert by_name["A220->B110"]["tmax_ab"] == 114.0
    assert by_name["A220->C110"]["reactance"] == 19.694


def test_process_lines_without_bus_parser(tmp_path: Path) -> None:
    # No bus data: overrides still apply, the trafo repair finds nothing.
    writer = _writer(_Store(_lines()[:3]), None)
    writer.process_lines(
        {
            "output_dir": tmp_path,
            "line_overrides": {"A220->B110": {"tmax": 300.0}},
            "trafo_rating_repair": "raise",
        }
    )
    by_name = {ln["name"]: ln for ln in writer.planning["system"]["line_array"]}
    assert by_name["A220->B110"]["tmax_ab"] == 300.0


def test_line_parser_round_trip_with_override(tmp_path: Path) -> None:
    path = tmp_path / "plpcnfli.dat"
    path.write_text(
        "# Archivo de configuracion de lineas (plpcnfli.dat)\n"
        "# Num.Lineas   Modela Perdidas  Perd.en.ERM   Ang. de Ref.\n"
        "         1          T             'M'         1000.d0\n"
        "# Caracteristicas de las Lineas\n"
        "# Nombre FMaxAB FMaxBA BarraA BarraB Tension R X ModPerd NTramos Oper\n"
        "'A220->B110'  114.0  114.0  1  2  220.0  0.121  12.667  T  3  T  F\n",
        encoding="utf-8",
    )
    parser = LineParser(path)
    parser.parse()
    lr.apply_line_overrides(parser.get_all(), {"A220->B110": {"tmax": 400.0}})
    line = parser.get_line_by_name("A220->B110")
    assert line is not None and line["tmax_ab"] == 400.0
