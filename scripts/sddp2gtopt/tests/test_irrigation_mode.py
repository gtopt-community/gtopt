"""Irrigation / minimum-outflow rules of PSR SDDP block studies.

``irrigation_mode="hard"`` (default): binding rules after a deliverability
screen against the water that can reach the plant; ``"soft"``: the ``.dat``
penalty, else the PSR priority-irrigation default (SDDP Manual de
Metodologia sec. 4.7: 1.1 x deficit cost x downstream production
coefficients).
"""

from __future__ import annotations

import pytest

from sddp2gtopt.sddp_case import (
    HM3_PER_M3S_H,
    SddpHydro,
    StageInfo,
    _apply_outflow_rules,
    _upstream_closure,
)

_STAGES = [StageInfo(2030, m, [100.0]) for m in (1, 2, 3)]


def _hydro(code: int, **kw: object) -> SddpHydro:
    base: dict[str, object] = {
        "code": code,
        "name": f"H{code}",
        "station": code,
        "downstream": None,
        "spill_to": None,
        "active": [True] * 3,
        "pot": [10.0] * 3,
        "pmax": [[10.0]] * 3,
        "fp": [1.0] * 3,
        "qmax": [0.0] * 3,
    }
    base.update(kw)
    return SddpHydro(**base)  # type: ignore[arg-type]


def test_upstream_closure_follows_turbined_and_spilled_water() -> None:
    hs = [
        _hydro(1, downstream=3),
        _hydro(2, spill_to=3, downstream=None),
        _hydro(3, downstream=9),  # 9 not modelled: bypassed to 4
        _hydro(4),
    ]
    up = _upstream_closure(hs, {9: 4})
    assert up[3] == {1, 2, 3}
    assert up[4] == {1, 2, 3, 4}
    assert up[1] == {1}


def test_soft_uses_dat_penalty_else_psr_priority_default() -> None:
    a = _hydro(1, downstream=2, fp=[0.5] * 3, irrigation=[4.0] * 3)
    b = _hydro(2, fp=[2.0] * 3, min_outflow=[1.0] * 3, min_outflow_cost=7.0)
    notes: list[str] = []
    inflows = {1: [[10.0] * 3], 2: [[10.0] * 3]}
    _apply_outflow_rules([a, b], inflows, _STAGES, 1000.0, {}, "soft", notes)
    # 1.1 x 1000 $/MWh x (0.5 + 2.0) MW/(m3/s) = $ per (m3/s)·h
    assert a.irrigation_cost == pytest.approx(1.1 * 1000.0 * 2.5)
    assert b.min_outflow_cost == pytest.approx(7.0)  # .dat penalty kept
    assert a.irrigation == [4.0] * 3  # soft: nothing screened
    assert "soft" in notes[-1]


def test_hard_keeps_deliverable_requirement_and_drops_penalties() -> None:
    a = _hydro(1, irrigation=[4.0] * 3, irrigation_cost=9.0)
    notes: list[str] = []
    _apply_outflow_rules([a], {1: [[5.0] * 3]}, _STAGES, 1000.0, {}, "hard", notes)
    assert a.irrigation == [4.0] * 3
    assert a.irrigation_cost == 0.0  # hard: no slack
    assert "all deliverable" in notes[-1]


def test_hard_screen_caps_undeliverable_run_of_river() -> None:
    # Run-of-river: 3 m3/s inflow in stage 2 cannot meet 4 m3/s irrigation
    # plus 2 m3/s minimum outflow -> 3 m3/s removed (irrigation first).
    a = _hydro(1, irrigation=[4.0] * 3, min_outflow=[2.0] * 3)
    notes: list[str] = []
    inflows = {1: [[10.0, 3.0, 10.0], [10.0, 8.0, 10.0]]}  # 2 scenarios
    _apply_outflow_rules([a], inflows, _STAGES, 1000.0, {}, "hard", notes)
    assert a.irrigation == pytest.approx([4.0, 1.0, 4.0])
    assert a.min_outflow == pytest.approx([2.0, 2.0, 2.0])
    cut = 3.0 * 100.0 * HM3_PER_M3S_H
    assert f"H1 -{cut:.1f} hm3" in notes[-1]


def test_hard_screen_counts_storage_and_upstream_water() -> None:
    # Own inflow 1 m3/s only, but 3 m3/s arrive spilled from upstream plant
    # 2 and the reservoir holds 0.72 hm3 = 2 m3/s for one 100 h stage.
    a = _hydro(1, irrigation=[6.0] * 3, vmin=0.0, vmax=10.0, eini=0.72)
    up = _hydro(2, spill_to=1)
    notes: list[str] = []
    inflows = {1: [[1.0] * 3], 2: [[3.0] * 3]}
    _apply_outflow_rules([a, up], inflows, _STAGES, 1000.0, {}, "hard", notes)
    # stage 1: 4 + 2 (storage) = 6 deliverable; then storage is empty.
    assert a.irrigation == pytest.approx([6.0, 4.0, 4.0])
    assert "H1 -" in notes[-1]


def test_hard_screen_subtracts_upstream_irrigation() -> None:
    up = _hydro(2, downstream=1, irrigation=[3.0] * 3)
    a = _hydro(1, min_outflow=[5.0] * 3)
    notes: list[str] = []
    inflows = {1: [[1.0] * 3], 2: [[5.0] * 3]}
    _apply_outflow_rules([a, up], inflows, _STAGES, 1000.0, {}, "hard", notes)
    assert up.irrigation == pytest.approx([3.0] * 3)
    assert a.min_outflow == pytest.approx([3.0] * 3)  # 1 + 5 - 3


def test_invalid_mode_rejected(tmp_path) -> None:  # type: ignore[no-untyped-def]
    from sddp2gtopt.sddp_case import load_sddp_block_case  # noqa: PLC0415

    with pytest.raises(ValueError, match="irrigation_mode"):
        load_sddp_block_case(tmp_path, irrigation_mode="maybe")
