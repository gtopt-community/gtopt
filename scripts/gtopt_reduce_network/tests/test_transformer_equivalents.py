# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Equivalent lines that carry a transformer are written as one.

gtopt's input sanity check judges a branch's X/R against the transformer
ceiling (``transformer_xr_max``) only when it is a transformer: tagged
``type: "transformer"`` or joining bus voltages more than 5 % apart.  An
equivalent is written in p.u. with ``voltage = 10`` (not a kV), so the
reducer must tag the equivalents with a transformer among their originals.
"""

from __future__ import annotations

import copy
from typing import Any

import pytest

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._reduce import (
    PU_LINE_VOLTAGE,
    ReduceConfig,
    _build_line_array,
    _known_kv,
    _mark_transformer_equivalents,
    is_transformer_line,
    reduce_case,
)

_GROUPS = {1: "A", 2: "A", 3: "A", 4: "B", 5: "B", 6: "B"}


def _case(raw: dict[str, Any]) -> Case:
    case = Case(raw=raw)
    _index_buses(case)
    return case


def _with_kv(base: Case, kv: dict[int, float]) -> Case:
    raw = copy.deepcopy(base.raw)
    for bus in raw["system"]["bus_array"]:
        if int(bus["uid"]) in kv:
            bus["voltage"] = kv[int(bus["uid"])]
    return _case(raw)


def _line(case: Case, uid: int) -> dict[str, Any]:
    return next(ln for ln in case.array("line_array") if int(ln["uid"]) == uid)


# ── is_transformer_line / _known_kv ─────────────────────────────────────────


@pytest.mark.parametrize(
    ("line", "kv_a", "kv_b", "expected"),
    [
        ({"type": "transformer"}, None, None, True),
        ({"type": " Transformer "}, 220.0, 220.0, True),
        ({"tap_ratio": 1.02}, None, None, True),
        ({"phase_shift_deg": 0.0}, None, None, True),
        ({}, 220.0, 154.0, True),
        ({}, 500.0, 220.0, True),
        ({}, 220.0, 225.0, False),  # within 5 %: same level
        ({}, 220.0, None, False),  # one kV unknown
        ({}, None, None, False),
        ({"type": "dc"}, 220.0, 220.0, False),
        ({"type": 7}, 220.0, 220.0, False),
    ],
)
def test_is_transformer_line(
    line: dict[str, Any], kv_a: float | None, kv_b: float | None, expected: bool
) -> None:
    assert is_transformer_line(line, kv_a, kv_b) is expected


def test_known_kv() -> None:
    assert _known_kv(None) is None
    assert _known_kv({"uid": 1}) is None
    assert _known_kv({"voltage": True}) is None
    assert _known_kv({"voltage": "bus_voltage_stem"}) is None
    assert _known_kv({"voltage": 1.0}) is None  # p.u. placeholder
    assert _known_kv({"voltage": 0.0}) is None
    assert _known_kv({"voltage": 220}) == pytest.approx(220.0)


# ── reduce_case: fixed bus groups (no local simplify) ──────────────────────


def test_tie_across_kv_levels_is_a_transformer(two_clusters_case: Case) -> None:
    case = _with_kv(two_clusters_case, {1: 220, 2: 220, 3: 220, 4: 154, 5: 154, 6: 154})
    result = reduce_case(case, ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS)))
    (line,) = result.case.array("line_array")
    assert line["type"] == "transformer"
    assert line["voltage"] == pytest.approx(PU_LINE_VOLTAGE)
    assert line["reactance"] > 0.0
    # the representatives keep their real kV
    kv = {int(b["uid"]): b.get("voltage") for b in result.case.array("bus_array")}
    assert kv == {1: 220, 4: 154}
    assert result.aggregated_lines[0].has_transformer


def test_same_kv_tie_is_a_line(two_clusters_case: Case) -> None:
    case = _with_kv(two_clusters_case, {u: 220 for u in range(1, 7)})
    result = reduce_case(case, ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS)))
    (line,) = result.case.array("line_array")
    assert "type" not in line
    assert not result.aggregated_lines[0].has_transformer


def test_no_bus_kv_is_a_line(two_clusters_case: Case) -> None:
    result = reduce_case(
        two_clusters_case, ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS))
    )
    (line,) = result.case.array("line_array")
    assert "type" not in line


def test_tagged_transformer_between_same_kv_groups(two_clusters_case: Case) -> None:
    # The equivalent's end buses (the group representatives) are both
    # 220 kV, so their kVs cannot tell; the original's tag does.
    raw = copy.deepcopy(two_clusters_case.raw)
    for bus in raw["system"]["bus_array"]:
        bus["voltage"] = 220
    raw["system"]["line_array"][2]["type"] = "transformer"  # the b2-b5 tie
    result = reduce_case(
        _case(raw), ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS))
    )
    (line,) = result.case.array("line_array")
    assert line["type"] == "transformer"


def test_transformer_inside_a_group_does_not_mark_the_corridor(
    two_clusters_case: Case,
) -> None:
    # b1-b2 is a transformer, but it vanishes inside group A.
    case = _with_kv(two_clusters_case, {1: 500, 2: 220, 3: 220, 4: 220, 5: 220, 6: 220})
    result = reduce_case(case, ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS)))
    (line,) = result.case.array("line_array")
    assert "type" not in line


# ── reduce_case: local simplify merges the transformer into a synthetic ────


def _chain_case() -> Case:
    """b1 (gen, 220) ── b2 (220, no injection) ══ b3 (load, 154).

    Local simplify eliminates b2: the two lines become one synthetic
    series line carrying both originals, one of them the 220/154 kV
    transformer b2-b3.
    """
    return _case(
        {
            "options": {},
            "simulation": {},
            "system": {
                "bus_array": [
                    {"uid": 1, "name": "b1", "voltage": 220},
                    {"uid": 2, "name": "b2", "voltage": 220},
                    {"uid": 3, "name": "b3", "voltage": 154},
                ],
                "line_array": [
                    {
                        "uid": 1,
                        "bus_a": "b1",
                        "bus_b": "b2",
                        "reactance": 0.05,
                        "resistance": 0.005,
                        "tmax_ab": 100,
                        "tmax_ba": 100,
                    },
                    {
                        "uid": 2,
                        "bus_a": "b2",
                        "bus_b": "b3",
                        "reactance": 0.10,
                        "resistance": 0.0005,
                        "tmax_ab": 80,
                        "tmax_ba": 80,
                    },
                ],
                "generator_array": [{"uid": 1, "bus": "b1", "capacity": 500}],
                "demand_array": [{"uid": 1, "bus": "b3", "lmax": 100}],
            },
        }
    )


def test_transformer_chain_is_not_series_merged() -> None:
    """Local simplify never merges a chain through a transformer (b2–b3
    joins 220 and 154 kV): b2 survives it and is clustered with b1 (the
    shorter electrical distance), so the corridor is the transformer
    itself and is written as one."""
    result = reduce_case(_chain_case(), ReduceConfig(target_buses=2))
    assert 2 not in result.eliminated_buses
    (line,) = result.case.array("line_array")
    assert line["type"] == "transformer"
    (agg,) = result.aggregated_lines
    assert agg.absorbed == [2]


# ── helpers on their own ───────────────────────────────────────────────────


def test_mark_skips_dc_and_cases_without_transformers(
    two_clusters_case: Case,
) -> None:
    ac = AggregatedLine(
        uid=10,
        name="agg_1_4",
        bus_a_uid=1,
        bus_b_uid=4,
        reactance=0.1,
        resistance=0.001,
        tmax_ab=50.0,
        tmax_ba=50.0,
        absorbed=[3],
    )
    dc = AggregatedLine(
        uid=11,
        name="aggdc_1_4",
        bus_a_uid=1,
        bus_b_uid=4,
        reactance=None,
        resistance=0.0,
        tmax_ab=50.0,
        tmax_ba=50.0,
        absorbed=[3],
        is_dc=True,
    )
    # no transformer anywhere: nothing marked
    _mark_transformer_equivalents(two_clusters_case, [ac, dc], {})
    assert not ac.has_transformer and not dc.has_transformer

    # line 3 tagged: the AC equivalent is marked, the DC one never
    _line(two_clusters_case, 3)["type"] = "transformer"
    _mark_transformer_equivalents(two_clusters_case, [ac, dc], {})
    assert ac.has_transformer
    assert not dc.has_transformer
    out = _build_line_array([ac, dc], {1: "b1", 4: "b4"})
    assert out[0]["type"] == "transformer"
    assert out[1]["type"] == "dc"


def test_mark_tolerates_unresolvable_bus_refs(two_clusters_case: Case) -> None:
    _line(two_clusters_case, 3)["bus_b"] = "no_such_bus"
    _line(two_clusters_case, 1)["bus_a"] = None
    ac = AggregatedLine(
        uid=10,
        name="agg_1_4",
        bus_a_uid=1,
        bus_b_uid=4,
        reactance=0.1,
        resistance=0.001,
        tmax_ab=50.0,
        tmax_ba=50.0,
        absorbed=[3],
    )
    _mark_transformer_equivalents(two_clusters_case, [ac], {})
    assert not ac.has_transformer
