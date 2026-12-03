# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt2opendss.tighten (iterative AC tightening)."""

from __future__ import annotations

import pytest

from gtopt2opendss.tighten import tighten_vmax, tighten_vmin


def _planning() -> dict:
    return {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "S"},
                {"uid": 2, "name": "A", "vmin_pu": 0.94},
                {"uid": 3, "name": "B", "vmin_pu": 0.94},
                {"uid": 4, "name": "C"},
            ]
        }
    }


def test_raises_only_where_ac_is_lower() -> None:
    p = _planning()
    ldf = {"S": 1.0, "A": 0.95, "B": 0.96, "C": 0.9}
    ac = {"s": 1.0, "a": 0.94, "b": 0.97, "c": 0.8}
    changed = tighten_vmin(p, ldf, ac, extra=0.001)
    assert changed == {"A": pytest.approx(0.951)}
    buses = {b["name"]: b for b in p["system"]["bus_array"]}
    assert buses["B"]["vmin_pu"] == pytest.approx(0.94)
    assert "vmin_pu" not in buses["C"]  # no limit: nothing to tighten


def test_base_keeps_steps_from_compounding() -> None:
    p = _planning()
    base = {"A": 0.94, "B": 0.94}
    tighten_vmin(p, {"A": 0.95}, {"A": 0.94}, base_vmin=base)
    # the same gap again: vmin stays at base + gap, it does not add up
    again = tighten_vmin(p, {"A": 0.951}, {"A": 0.941}, base_vmin=base)
    assert not again
    assert p["system"]["bus_array"][1]["vmin_pu"] == pytest.approx(0.95)
    # a larger gap raises it further
    assert tighten_vmin(p, {"A": 0.96}, {"A": 0.94}, base_vmin=base) == {
        "A": pytest.approx(0.96)
    }


def test_vmax_lowers_only_where_ac_is_higher() -> None:
    p = {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "S"},
                {"uid": 2, "name": "A", "vmax_pu": 1.06},
                {"uid": 3, "name": "B", "vmax_pu": 1.06},
                {"uid": 4, "name": "C"},
            ]
        }
    }
    ldf = {"S": 1.0, "A": 1.06, "B": 1.05, "C": 1.0, "D": 1.0}
    ac = {"s": 1.0, "a": 1.10, "b": 1.04, "c": 1.2}
    changed = tighten_vmax(p, ldf, ac, extra=0.001)
    assert changed == {"A": pytest.approx(1.019)}
    buses = {b["name"]: b for b in p["system"]["bus_array"]}
    assert buses["B"]["vmax_pu"] == pytest.approx(1.06)
    assert "vmax_pu" not in buses["C"]
    # base limit: the same gap does not compound
    base = {"A": 1.06}
    assert not tighten_vmax(p, {"A": 1.019}, {"A": 1.059}, base_vmax=base, extra=0.001)
