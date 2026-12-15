# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.line_ties (bus couplers as explicit ties)."""

from __future__ import annotations

import logging
from typing import Any

import pytest

from gtopt_shared.line_ties import declare_ties, find_couplers


def _line(name: str, x: Any, v: Any = 220.0, **kw: Any) -> dict[str, Any]:
    out: dict[str, Any] = {"name": name, "reactance": x, "bus_a": 1, "bus_b": 2}
    if v is not None:
        out["voltage"] = v
    out.update(kw)
    return out


def _network() -> list[dict[str, Any]]:
    """Six 220 kV lines (median X = 40 Ohm) plus a few special branches."""
    lines = [_line(f"l{i}", 30.0 + 4.0 * i, resistance=5.0) for i in range(6)]
    lines += [
        # PLP aux tie: X = 0.1 Ohm, below gtopt's absolute floor 1e-6 p.u.
        _line("aux", 0.1, resistance=0.0, use_line_losses=False),
        # coupler-like (X/R = 1.5), 1/80 of the class median, above floor
        _line(
            "coupler",
            0.6,
            resistance=0.4,
            use_line_losses=True,
            loss_segments=8,
            line_losses_mode="piecewise",
        ),
        # genuine short line (X/R = 8), same magnitude: kept
        _line("short", 0.6, resistance=0.075),
        # schedule-backed resistance: unknown, kept by the class test
        _line("sched_r", 0.6, resistance="resistance"),
        # no resistance at all: coupler-like
        _line("no_r", 0.6),
    ]
    return lines


def test_find_couplers_selects_ties_and_coupler_like_outliers() -> None:
    lines = _network()
    names = [lines[i]["name"] for i in find_couplers(lines)]
    assert names == ["aux", "coupler", "no_r"]


def test_declare_ties_rewrites_in_place_and_logs(
    caplog: pytest.LogCaptureFixture,
) -> None:
    lines = _network()
    with caplog.at_level(logging.INFO, logger="gtopt_shared.line_ties"):
        names = declare_ties(lines)
    assert names == ["aux", "coupler", "no_r"]
    coupler = next(ln for ln in lines if ln["name"] == "coupler")
    assert coupler["reactance"] == 0.0
    assert coupler["use_line_losses"] is False
    for key in ("resistance", "loss_segments", "line_losses_mode"):
        assert key not in coupler
    assert coupler["bus_a"] == 1 and coupler["voltage"] == 220.0
    short = next(ln for ln in lines if ln["name"] == "short")
    assert short["reactance"] == 0.6 and short["resistance"] == 0.075
    assert "3 bus coupler(s)" in caplog.text


def test_raw_mode_keeps_everything() -> None:
    lines = _network()
    assert not declare_ties(lines, mode="raw")
    assert lines == _network()


def test_unknown_mode_rejected() -> None:
    with pytest.raises(ValueError, match="coupler_mode"):
        declare_ties([], mode="merge")


def test_no_scalar_reactance_no_ties() -> None:
    lines = [
        _line("a", "reactance"),
        _line("b", 0.0),
        _line("c", None),
        _line("d", True),
        _line("e", float("nan")),
        _line("f", 1.0, v="voltage"),
        _line("g", 1.0, v=0.0),
    ]
    assert not find_couplers(lines)
    assert not declare_ties(lines)


def test_class_rule_uses_bus_kv_and_transformer_class() -> None:
    # 220 kV lines, plus five 220/110 transformers with large X: the
    # low-X transformer branch is judged in the transformer class.
    buses = [
        {"uid": 1, "name": "A", "voltage": 220.0},
        {"uid": 2, "name": "B", "voltage": 220.0},
        {"uid": 3, "name": "T", "voltage": 110.0},
        {"uid": 4, "name": "pu", "voltage": 1.0},
        {"uid": 5, "voltage": None},
        {"name": "no_uid", "voltage": 66.0},
    ]
    lines = [_line(f"l{i}", 40.0, v=None, resistance=4.0) for i in range(5)]
    lines += [
        {"name": f"t{i}", "reactance": 60.0, "bus_a": 1, "bus_b": "T"} for i in range(5)
    ]
    # transformer at 1/100 of its class median, X/R = 1 -> declared
    lines.append(
        {"name": "t_low", "reactance": 0.6, "bus_a": "A", "bus_b": 3, "resistance": 0.6}
    )
    # unknown kV on both ends, no line voltage: own "p.u." class (too small)
    lines.append({"name": "pu_line", "reactance": 40.0, "bus_a": 4, "bus_b": 5})
    names = [lines[i]["name"] for i in find_couplers(lines, buses)]
    assert names == ["t_low"]


def test_line_kv_class_when_buses_unknown() -> None:
    lines = [_line(f"l{i}", 40.0, resistance=4.0) for i in range(5)]
    lines[0]["bus_a"] = 99  # bus not in the list: falls back to line kV
    lines.append(_line("c", 0.3, resistance=0.0))
    assert [lines[i]["name"] for i in find_couplers(lines, [])] == ["c"]


def test_toy_network_below_absolute_floor_keeps_reactances() -> None:
    # every branch X = 0.02-0.03 Ohm at 220 kV (|X|/V2 ~ 5e-7 < 1e-6):
    # toy data, not couplers
    lines = [_line(f"l{i}", 0.02 + 0.002 * i) for i in range(5)]
    assert not find_couplers(lines)


def test_tie_floor_is_per_voltage_level() -> None:
    """gtopt's relative floor uses the median of the branch's own level.

    Six LV drops (|X/V²| = 4.6e-2) outnumber four MV sections (3.2e-4): a
    pooled median would put the floor at 4.6e-4 and declare the MV
    sections couplers; per level the MV floor is 3.2e-6.
    """
    lines = [_line(f"lv{i}", 2e-3, v=0.208, resistance=4e-3) for i in range(6)]
    lines += [_line(f"mv{i}", 0.05, v=12.47, resistance=0.1) for i in range(4)]
    lines.append(_line("mv_switch", 1e-5, v=12.47, resistance=0.0))
    assert [lines[i]["name"] for i in find_couplers(lines)] == ["mv_switch"]
