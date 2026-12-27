# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of ``exact-reduce`` on tiny hand-built networks."""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_shared.dataframe import write_parquet

from gtopt_reduce_network._exact_reduce import (
    ExactConfig,
    constraint_bus_refs,
    element_references,
    exact_reduce,
    line_reactance_pu,
    load_mapping,
    losses_globally_off,
    model_variants,
    recover_line_flows,
    save_mapping,
    tie_floor,
    uses_kirchhoff,
    uses_transport,
)
from gtopt_reduce_network._exact_recover import recover_exact_flows
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network.main import main


def _line(
    uid: int, a: str, b: str, x: float | None = 0.1, cap: Any = 100.0, **kw: Any
) -> dict[str, Any]:
    ln: dict[str, Any] = {"uid": uid, "name": f"l{uid}", "bus_a": a, "bus_b": b}
    if x is not None:
        ln["reactance"] = x
    if cap is not None:
        ln["tmax_ab"] = cap
        ln["tmax_ba"] = cap
    ln.update(kw)
    return ln


def _case(
    buses: list[str],
    lines: list[dict[str, Any]],
    *,
    gens: list[dict[str, Any]] | None = None,
    dems: list[dict[str, Any]] | None = None,
    model: dict[str, Any] | None = None,
    options: dict[str, Any] | None = None,
    system: dict[str, Any] | None = None,
) -> Case:
    raw: dict[str, Any] = {
        "options": {"model_options": dict(model or {}), **(options or {})},
        "simulation": {},
        "system": {
            "bus_array": [{"uid": i + 1, "name": n} for i, n in enumerate(buses)],
            "line_array": lines,
            "generator_array": gens or [],
            "demand_array": dems or [],
            **(system or {}),
        },
    }
    case = Case(raw=raw)
    _index_buses(case)
    return case


def _gen(uid: int, bus: str, pmax: Any = 50.0, **kw: Any) -> dict[str, Any]:
    return {"uid": uid, "name": f"g{uid}", "bus": bus, "pmax": pmax, **kw}


def _dem(uid: int, bus: str, lmax: Any = 50.0, **kw: Any) -> dict[str, Any]:
    return {"uid": uid, "name": f"d{uid}", "bus": bus, "lmax": lmax, **kw}


def _lines_by_pair(case: Case) -> dict[tuple[str, str], dict[str, Any]]:
    return {
        tuple(sorted((str(ln["bus_a"]), str(ln["bus_b"])))): ln
        for ln in case.array("line_array")
    }


# Terminal buses g / d host 500 MW, more than any test line carries, so
# their antennas always stay and only the rule under test fires.
_GEN = [_gen(1, "g", 500.0)]
_DEM = [_dem(1, "d", 500.0)]


# ---------------------------------------------------------------------------
# parallel merge
# ---------------------------------------------------------------------------


def test_parallel_kirchhoff_share_capacity() -> None:
    case = _case(
        ["g", "d"],
        [
            _line(1, "g", "d", 0.1, 100.0),
            _line(2, "d", "g", 0.3, 60.0),  # reversed orientation
        ],
        gens=_GEN,
        dems=_DEM,
    )
    res = exact_reduce(case)
    (ln,) = res.case.array("line_array")
    x_eq = 1.0 / (1.0 / 0.1 + 1.0 / 0.3)
    assert ln["reactance"] == pytest.approx(x_eq)
    # shares 0.75 / 0.25: limits 100/0.75 and 60/0.25 -> the first binds
    assert ln["tmax_ab"] == pytest.approx(100.0 / 0.75)
    assert res.summary["rules"]["parallel-merge"] == 1
    rows = {r["uid"]: r for r in res.mapping["lines"]}
    assert rows[1]["share_pos"] == pytest.approx(0.75)
    assert rows[2]["sign"] == -1
    assert rows[2]["share_pos"] == pytest.approx(0.25)
    assert res.linemap[0].rule == "parallel-merge"
    flows = recover_line_flows(res.mapping, {ln["uid"]: np.array([40.0, -8.0])})
    assert flows[1] == pytest.approx([30.0, -6.0])
    assert flows[2] == pytest.approx([-10.0, 2.0])


def test_parallel_transport_sum_and_capacity_shares() -> None:
    case = _case(
        ["g", "d"],
        [
            _line(1, "g", "d", 0.1, 100.0),
            _line(2, "g", "d", 0.3, None, tmax_ab=60.0, tmax_ba=20.0),
        ],
        gens=_GEN,
        dems=_DEM,
        model={"use_kirchhoff": False},
    )
    res = exact_reduce(case)
    (ln,) = res.case.array("line_array")
    assert "reactance" not in ln
    assert ln["tmax_ab"] == pytest.approx(160.0)
    assert ln["tmax_ba"] == pytest.approx(120.0)
    assert res.summary["model"] == "transport"
    rows = {r["uid"]: r for r in res.mapping["lines"]}
    assert rows[2]["share_pos"] == pytest.approx(60.0 / 160.0)
    assert rows[2]["share_neg"] == pytest.approx(20.0 / 120.0)


def test_parallel_transport_unlimited_member_takes_all() -> None:
    case = _case(
        ["g", "d"],
        [
            _line(1, "g", "d", cap=None),
            _line(2, "g", "d", cap=50.0),
            _line(3, "g", "d", cap=0.0),
        ],
        gens=_GEN,
        dems=_DEM,
        model={"use_kirchhoff": False},
    )
    res = exact_reduce(case, ExactConfig(antennas=False))
    (ln,) = res.case.array("line_array")
    assert "tmax_ab" not in ln and "tmax_ba" not in ln
    rows = {r["uid"]: r for r in res.mapping["lines"]}
    assert rows[1]["share_pos"] == 1.0 and rows[2]["share_pos"] == 0.0


def test_parallel_transport_zero_caps_split_evenly() -> None:
    case = _case(
        ["g", "d"],
        [_line(1, "g", "d", cap=0.0), _line(2, "g", "d", cap=0.0)],
        gens=_GEN,
        dems=_DEM,
        model={"use_kirchhoff": False},
    )
    rows = {r["uid"]: r for r in exact_reduce(case).mapping["lines"]}
    assert rows[1]["share_pos"] == 0.5


def test_parallel_mixed_levels_only_when_share_equals_sum() -> None:
    cascade = {
        "cascade_options": {
            "level_array": [
                {"model_options": {"use_single_bus": True}},
                {"model_options": {"use_kirchhoff": False}},
                {"model_options": {"use_kirchhoff": True}},
                {"name": "no options"},
            ]
        }
    }
    proportional = _case(
        ["g", "d"],
        [_line(1, "g", "d", 0.1, 100.0), _line(2, "g", "d", 0.2, 50.0)],
        gens=_GEN,
        dems=_DEM,
        options=cascade,
    )
    res = exact_reduce(proportional)
    assert res.summary["model"] == "kirchhoff+transport"
    assert len(res.case.array("line_array")) == 1
    assert res.case.array("line_array")[0]["tmax_ab"] == pytest.approx(150.0)

    skewed = _case(
        ["g", "d"],
        [_line(1, "g", "d", 0.1, 100.0), _line(2, "g", "d", 0.2, 90.0)],
        gens=_GEN,
        dems=_DEM,
        options=cascade,
    )
    res = exact_reduce(skewed)
    assert len(res.case.array("line_array")) == 2
    assert res.summary["rules"]["parallel-kept-mixed"] == 1


def test_parallel_never_creates_a_tie_and_respects_voltage_class() -> None:
    tiny = _case(
        ["g", "d"],
        [_line(1, "g", "d", 1.5e-6), _line(2, "g", "d", 1.5e-6)],
        gens=_GEN,
        dems=_DEM,
        model={"tiny_reactance_rel_threshold": 0.0},
    )
    assert len(exact_reduce(tiny).case.array("line_array")) == 2
    mixed_units = _case(
        ["g", "d"],
        [_line(1, "g", "d", 0.1), _line(2, "g", "d", 0.1, voltage=220.0)],
        gens=_GEN,
        dems=_DEM,
    )
    assert len(exact_reduce(mixed_units).case.array("line_array")) == 2


def test_parallel_with_voltage_keeps_x_over_v2() -> None:
    case = _case(
        ["g", "d"],
        [
            _line(1, "g", "d", 48.4, voltage=220.0),
            _line(2, "g", "d", 48.4, voltage=220.0),
        ],
        gens=_GEN,
        dems=_DEM,
    )
    (ln,) = exact_reduce(case).case.array("line_array")
    assert ln["voltage"] == 220.0
    assert ln["reactance"] == pytest.approx(24.2)


# ---------------------------------------------------------------------------
# series merge
# ---------------------------------------------------------------------------


def test_series_merge_sums_x_and_takes_min_capacity() -> None:
    case = _case(
        ["g", "m", "d"],
        [
            _line(1, "g", "m", 0.1, None, tmax_ab=80.0, tmax_ba=30.0),
            _line(2, "d", "m", 0.2, None, tmax_ab=40.0, tmax_ba=70.0),
        ],
        gens=_GEN,
        dems=_DEM,
    )
    res = exact_reduce(case)
    (ln,) = res.case.array("line_array")
    assert ln["reactance"] == pytest.approx(0.3)
    assert (ln["bus_a"], ln["bus_b"]) == ("g", "d")
    assert ln["tmax_ab"] == pytest.approx(70.0)  # g→m 80, m→d 70
    assert ln["tmax_ba"] == pytest.approx(30.0)  # d→m 40, m→g 30
    assert [b["name"] for b in res.case.array("bus_array")] == ["g", "d"]
    assert {r.original_bus_uid: r.cluster_bus_uid for r in res.busmap}[2] == 1
    rows = {r["uid"]: r for r in res.mapping["lines"]}
    assert rows[1]["sign"] == 1 and rows[2]["sign"] == -1
    assert res.summary["rules"]["series-merge"] == 1


def test_series_then_parallel_then_series() -> None:
    # g ── m1 ── d plus a direct g ── d: series, then parallel
    case = _case(
        ["g", "m1", "d"],
        [_line(1, "g", "m1", 0.1), _line(2, "m1", "d", 0.1), _line(3, "g", "d", 0.2)],
        gens=_GEN,
        dems=_DEM,
    )
    res = exact_reduce(case)
    assert len(res.case.array("line_array")) == 1
    assert res.case.array("line_array")[0]["reactance"] == pytest.approx(0.1)
    rule = {r.original_line_uid: r.rule for r in res.linemap}
    assert rule[1] == "parallel-merge+series-merge"


def test_series_blocked_by_injection_transformer_kv_and_units() -> None:
    base = {"gens": _GEN, "dems": _DEM}
    with_load = _case(
        ["g", "m", "d"],
        [_line(1, "g", "m"), _line(2, "m", "d")],
        gens=_GEN,
        dems=[*_DEM, _dem(2, "m")],
    )
    assert len(exact_reduce(with_load).case.array("line_array")) == 2
    xfmr = _case(
        ["g", "m", "d"],
        [_line(1, "g", "m", type="transformer"), _line(2, "m", "d")],
        **base,
    )
    assert len(exact_reduce(xfmr).case.array("line_array")) == 2
    kv = _case(
        ["g", "m", "d"],
        [
            _line(1, "g", "m", 48.4, voltage=220.0),
            _line(2, "m", "d", 1.0, voltage=110.0),
        ],
        **base,
    )
    assert len(exact_reduce(kv).case.array("line_array")) == 2
    units = _case(
        ["g", "m", "d"],
        [_line(1, "g", "m", 48.4, voltage=220.0), _line(2, "m", "d", 0.1)],
        **base,
    )
    assert len(exact_reduce(units).case.array("line_array")) == 2
    loop = _case(  # m hangs on g twice: parallel first, then a dead end
        ["g", "m", "d"],
        [_line(1, "g", "m"), _line(2, "m", "g"), _line(3, "g", "d")],
        **base,
    )
    res = exact_reduce(loop, ExactConfig(parallel=False, dead_ends=False))
    assert len(res.case.array("line_array")) == 3


# ---------------------------------------------------------------------------
# dead ends and antennas
# ---------------------------------------------------------------------------


def test_dead_end_chain_removed() -> None:
    case = _case(
        ["g", "d", "x", "y"],
        [_line(1, "g", "d"), _line(2, "d", "x"), _line(3, "x", "y")],
        gens=_GEN,
        dems=_DEM,
    )
    res = exact_reduce(case)
    assert [b["name"] for b in res.case.array("bus_array")] == ["g", "d"]
    assert res.summary["rules"]["dead-end"] == 2
    busmap = {r.original_bus_uid: r.cluster_bus_uid for r in res.busmap}
    assert busmap[4] == 2  # y -> x -> d
    flows = recover_line_flows(res.mapping, {})
    assert flows[2] == 0.0 and flows[3] == 0.0
    no_rule = exact_reduce(case, ExactConfig(dead_ends=False))
    # x is still a bare degree-2 bus: d ── y in series, y stays
    assert len(no_rule.case.array("line_array")) == 2
    assert no_rule.summary["rules"]["dead-end"] == 0


def test_antenna_collapses_when_never_binding() -> None:
    case = _case(
        ["p", "q", "leaf"],
        [
            _line(1, "p", "q"),
            _line(2, "leaf", "p", cap=None, tmax_ab=60.0, tmax_ba=30.0),
        ],
        gens=[_gen(1, "q", 500.0), _gen(2, "leaf", [[40.0, 60.0]], pmin=-5.0)],
        dems=[_dem(1, "p", 100.0), _dem(2, "leaf", 25.0)],
    )
    res = exact_reduce(case)
    assert res.summary["rules"]["antenna"] == 1
    assert len(res.case.array("line_array")) == 1
    moved = {g["name"]: g["bus"] for g in res.case.array("generator_array")}
    assert moved["g2"] == "p"
    assert res.mapping["leaf_components"] == {"3": {"generators": [2], "demands": [2]}}
    agg = {
        (a.component_kind, a.component_uid): a.cluster_bus_uid for a in res.aggregator
    }
    assert agg[("generator", 2)] == 1
    flows = recover_line_flows(res.mapping, {}, injections={3: np.array([10.0, -4.0])})
    assert flows[2] == pytest.approx([10.0, -4.0])
    assert 2 not in recover_line_flows(res.mapping, {})


@pytest.mark.parametrize(
    ("gen", "dem", "cap"),
    [
        (_gen(2, "leaf", 61.0), None, 60.0),  # export over tmax
        (None, _dem(2, "leaf", 31.0), 60.0),  # import over tmax back
        (_gen(2, "leaf", 10.0, pmin=-31.0), None, 60.0),  # pumping import
        (_gen(2, "leaf", "pmax_file"), None, 60.0),  # unknown bound
        (_gen(2, "leaf", None), None, 60.0),  # no pmax, no capacity
        (_gen(2, "leaf", 10.0, pmin="pmin_file"), None, 60.0),
        (_gen(2, "leaf", 10.0, expcap=5.0), None, 60.0),  # expansion
        (None, _dem(2, "leaf", ["x"]), 60.0),
        (None, _dem(2, "leaf", []), 60.0),
    ],
)
def test_antenna_kept_when_it_may_bind(
    gen: dict[str, Any] | None, dem: dict[str, Any] | None, cap: float
) -> None:
    if gen is not None and gen["pmax"] is None:
        del gen["pmax"]
    case = _case(
        ["p", "q", "leaf"],
        [
            _line(1, "p", "q"),
            _line(2, "leaf", "p", cap=None, tmax_ab=cap, tmax_ba=30.0),
        ],
        gens=[_gen(1, "q", 500.0), *([gen] if gen else [])],
        dems=[_dem(1, "p", 100.0), *([dem] if dem else [])],
    )
    res = exact_reduce(case)
    assert res.summary["rules"]["antenna"] == 0
    assert "leaf" in res.case.bus_uid_by_name
    assert res.summary["rules"]["antenna-kept"] == 2  # leaf and q


def test_antenna_capacity_fallback_and_cascaded_subtree() -> None:
    # leaf2 ── leaf1 ── p ── q : leaf2 folds into leaf1, then leaf1 into p
    case = _case(
        ["p", "q", "leaf1", "leaf2"],
        [_line(1, "p", "q"), _line(2, "leaf1", "p"), _line(3, "leaf2", "leaf1")],
        gens=[
            _gen(1, "q", 500.0),
            _gen(2, "leaf2", None, capacity=20.0),
            _gen(3, "leaf1", 10.0),
        ],
        dems=[_dem(1, "p", 101.0)],  # p's own antenna would bind
    )
    del case.array("generator_array")[1]["pmax"]
    res = exact_reduce(case)
    assert res.summary["rules"]["antenna"] == 2
    comps = res.mapping["leaf_components"]
    assert comps["3"]["generators"] == [2, 3]
    assert comps["4"]["generators"] == [2]
    assert (
        exact_reduce(case, ExactConfig(antennas=False)).summary["rules"]["antenna"] == 0
    )


# ---------------------------------------------------------------------------
# protection and frozen lines
# ---------------------------------------------------------------------------


def _chain(**kw: Any) -> Case:
    """g ── m ── d: one series merge when nothing protects it."""
    lines = kw.pop("lines", [_line(1, "g", "m"), _line(2, "m", "d")])
    return _case(["g", "m", "d"], lines, gens=_GEN, dems=_DEM, **kw)


def _merged(case: Case, cfg: ExactConfig | None = None) -> bool:
    return len(exact_reduce(case, cfg).case.array("line_array")) == 1


def test_chain_merges_unprotected() -> None:
    assert _merged(_chain())


@pytest.mark.parametrize(
    "system",
    [
        {
            "user_constraint_array": [
                {"name": "u", "expression": 'line("l1").flow <= 5'}
            ]
        },
        {"user_constraint_array": [{"name": "u", "expression": 'bus("m").theta <= 1'}]},
        {"line_commitment_array": [{"uid": 1, "line": "l2"}]},
        {
            "contingency_array": [
                {"uid": 1, "name": "c", "lines": ["l1"], "monitored": []}
            ]
        },
        {"contingency_array": [{"uid": 1, "name": "c", "monitored": [2]}]},
        {"flowgate_array": [{"uid": 1, "name": "f", "lines": ["l1"], "max_flow": 5}]},
        {"battery_array": [{"uid": 1, "name": "bat", "bus": "m"}]},
        {"reserve_zone_array": [{"uid": 1, "name": "z", "buses": ["m"], "flag": True}]},
    ],
)
def test_references_protect(system: dict[str, Any]) -> None:
    assert not _merged(_chain(system=system))


def test_cli_protection_and_bus_fields() -> None:
    assert not _merged(_chain(), ExactConfig(protected_line_uids=(1,)))
    assert not _merged(_chain(), ExactConfig(protected_buses=("m",)))
    assert not _merged(_chain(), ExactConfig(protected_buses=("2",)))
    assert _merged(_chain(), ExactConfig(protected_buses=("nope",)))
    with pytest.raises(ValueError, match="not in line_array"):
        exact_reduce(_chain(), ExactConfig(protected_line_uids=(99,)))
    ref = _chain()
    ref.array("bus_array")[1]["reference_theta"] = 0.0
    assert not _merged(ref)
    sched = _chain()
    sched.array("bus_array")[1]["active"] = "bus_active"
    assert not _merged(sched)
    plain = _chain()
    plain.array("bus_array")[1].update(voltage=220.0, lat=1.0, active=1)
    assert _merged(plain)


def test_pampl_files_protect(tmp_path: Path) -> None:
    (tmp_path / "uc_a.pampl").write_text(
        'constraint c1: bus("m").theta <= 1;\n', encoding="utf-8"
    )
    cfg = ExactConfig(input_dir=str(tmp_path))
    assert not _merged(_chain(), cfg)  # glob fallback
    listed = _chain(system={"user_constraint_files": ["uc_b.pampl", "missing.pampl"]})
    (tmp_path / "uc_b.pampl").write_text(
        'constraint c2: line("l2").flow <= 1;\n', encoding="utf-8"
    )
    assert not _merged(listed, cfg)
    assert constraint_bus_refs(_chain(), None) == set()


@pytest.mark.parametrize(
    ("extra", "reason"),
    [
        ({"expcap": 10.0}, "field:expcap"),
        ({"tcost": 1.0}, "field:tcost"),
        ({"active": "line_active"}, "active schedule"),
        ({"active": False}, "active schedule"),
        ({"tap_ratio": 1.05}, "tap_ratio"),
        ({"phase_shift_deg": "ps"}, "phase_shift_deg"),
        ({"tmax_ab": "tmax_file"}, "tmax_ab schedule"),
        ({"resistance": "r_file"}, "resistance schedule"),
        ({"resistance": 0.01}, "losses"),
        ({"lossfactor": 0.02}, "losses"),
        ({"voltage": "v_file"}, "voltage schedule"),
        ({"reactance": "x_file"}, "reactance schedule"),
        ({"reactance": None}, "dc link"),
        ({"reactance": 0.0}, "tie"),
        ({"bus_b": "g"}, "unresolved endpoints"),
        ({"bus_b": "nowhere"}, "unresolved endpoints"),
    ],
)
def test_frozen_lines(extra: dict[str, Any], reason: str) -> None:
    ln = _line(1, "g", "m")
    ln.update(extra)
    if ln.get("reactance", 1) is None:
        del ln["reactance"]
    res = exact_reduce(_chain(lines=[ln, _line(2, "m", "d")]))
    assert res.summary["frozen_lines"].get(reason) == 1
    assert 1 in {int(x["uid"]) for x in res.case.array("line_array")}


def test_neutral_tap_and_lossless_global_merge() -> None:
    neutral = _chain(
        lines=[_line(1, "g", "m", tap_ratio=1.0, phase_shift_deg=0), _line(2, "m", "d")]
    )
    # a neutral tap still marks a transformer: no series merge
    assert not _merged(neutral)
    lossy_off = _chain(
        lines=[_line(1, "g", "m", resistance=0.01), _line(2, "m", "d", lossfactor=0.0)],
        model={"use_line_losses": False},
    )
    assert _merged(lossy_off)
    mode_none = _chain(
        lines=[_line(1, "g", "m", resistance=0.01), _line(2, "m", "d")],
        model={"line_losses_mode": "none"},
    )
    assert _merged(mode_none)


def test_transport_merges_dc_links_and_ties() -> None:
    case = _chain(
        lines=[_line(1, "g", "m", None), _line(2, "m", "d", 0.0)],
        model={"use_kirchhoff": False},
    )
    assert _merged(case)


def test_kirchhoff_threshold_freezes_low_voltage() -> None:
    case = _chain(model={"kirchhoff_threshold": 50.0})
    case.array("bus_array")[1]["voltage"] = 23.0
    res = exact_reduce(case)
    assert res.summary["frozen_lines"]["bus without kirchhoff"] == 2
    off = _chain()
    off.array("bus_array")[1]["use_kirchhoff"] = False
    assert exact_reduce(off).summary["frozen_lines"]["bus without kirchhoff"] == 2
    dc = _chain(lines=[_line(1, "g", "m", type="DC"), _line(2, "m", "d")])
    assert exact_reduce(dc).summary["frozen_lines"]["dc link"] == 1


# ---------------------------------------------------------------------------
# tie floor
# ---------------------------------------------------------------------------


def test_tie_floor_per_level_global_and_off() -> None:
    lines = [
        _line(1, "g", "m", 4.84, voltage=220.0),  # 1e-4 pu
        _line(2, "m", "d", 4.84e-4, voltage=220.0),  # 1e-8 pu: tie
        _line(3, "g", "d", 0.1),  # 0.1 pu at V = 1
        _line(4, "g", "d", 0.2),
        _line(5, "g", "d", 0.002),  # 2e-3 < 0.01 · 0.2? no: < 1e-3 floor? no
    ]
    case = _case(["g", "m", "d"], lines, gens=_GEN, dems=_DEM)
    floor = tie_floor(case)
    assert set(floor.levels) == {1.0, 220.0}
    assert floor.levels[1.0] == pytest.approx(0.01 * 0.1)
    assert floor.is_tie(lines[1])
    assert not floor.is_tie(lines[0])
    assert not floor.is_tie(lines[4])
    assert floor.floor_of({"voltage": 66.0}) == pytest.approx(1e-6)
    assert floor.floor_of({"voltage": "v_file"}) == pytest.approx(1e-6)
    assert floor.max_floor == pytest.approx(1e-3)
    res = exact_reduce(case)
    assert res.case.options["model_options"]["tiny_reactance_rel_threshold"] == 0.0
    tie_line = next(ln for ln in res.case.array("line_array") if ln["uid"] == 2)
    assert tie_line["reactance"] == 0.0
    assert res.summary["ties_pinned"] == 1

    glob = _case(
        ["g", "m", "d"],
        lines,
        gens=_GEN,
        dems=_DEM,
        model={"tiny_reactance_rel_scope": "global"},
    )
    floor = tie_floor(glob)
    assert not floor.levels
    assert floor.global_floor > floor.abs_floor
    off = _case(
        ["g", "m", "d"],
        lines,
        gens=_GEN,
        dems=_DEM,
        model={"tiny_reactance_rel_threshold": 0, "dc_line_reactance_threshold": 1e-9},
    )
    floor = tie_floor(off)
    assert floor.global_floor == 1e-9 and not floor.is_tie(lines[1])
    res = exact_reduce(off)
    assert "tiny_reactance_rel_threshold" in res.case.options["model_options"]
    assert res.summary["ties_pinned"] == 0
    empty = _case(["g"], [], model={"tiny_reactance_rel_scope": "global"})
    assert tie_floor(empty).global_floor == 1e-6


def test_line_reactance_pu_shapes() -> None:
    assert line_reactance_pu({}) is None
    assert line_reactance_pu({"reactance": 0.1, "voltage": "v"}) is None
    assert line_reactance_pu({"reactance": 0.1, "voltage": 0.0}) is None
    assert line_reactance_pu(
        {"reactance": [0.0, 0.4], "voltage": [1.0, 2.0]}
    ) == pytest.approx(0.1)
    assert line_reactance_pu({"reactance": "x"}) is None
    assert line_reactance_pu({"reactance": 0.0}) is None
    assert line_reactance_pu({"reactance": [0.0]}) is None


def test_scheduled_reactance_near_floor_rejected() -> None:
    case = _chain(
        lines=[
            _line(1, "g", "m", [1e-9, 1e-9]),
            _line(2, "m", "d", 0.1),
            _line(3, "g", "d", 0.2),
        ]
    )
    with pytest.raises(ValueError, match="tiny_reactance_rel_threshold"):
        exact_reduce(case)
    case.options["model_options"]["tiny_reactance_rel_threshold"] = 0.0
    assert exact_reduce(case).summary["frozen_lines"]["reactance schedule"] == 1


# ---------------------------------------------------------------------------
# helpers, model detection, errors
# ---------------------------------------------------------------------------


def test_model_detection() -> None:
    assert uses_kirchhoff(_chain())
    assert not uses_transport(_chain())
    single = _chain(model={"use_single_bus": True})
    assert not uses_kirchhoff(single) and not uses_transport(single)
    assert exact_reduce(single).summary["model"] == "single_bus"
    flat = _chain(options={"use_kirchhoff": False})
    flat.options.pop("model_options")
    assert uses_transport(flat)
    assert model_variants(_chain(options={"cascade_options": {"level_array": []}})) == [
        model_variants(_chain())[0]
    ]
    assert not losses_globally_off(_chain())


def test_element_references_skip_movable_bus() -> None:
    case = _chain(
        system={
            "battery_array": [{"uid": 1, "bus": "m", "extra_line": "l1"}],
            "contingency_array": [
                {"uid": 2, "lines": [{"line": "l2", "coef": None}], "monitored": None}
            ],
        }
    )
    line_refs, bus_refs = element_references(case)
    assert line_refs == {"l1", "l2"} and bus_refs == {"m"}
    case.system["weird"] = "not a list"
    case.system["strange_array"] = ["not a dict"]
    assert element_references(case)[1] == {"m"}


def test_lindistflow_rejected() -> None:
    with pytest.raises(ValueError, match="leaf-eliminate"):
        exact_reduce(_chain(model={"network_model": "lindistflow"}))


def test_mapping_roundtrip_and_format_check(tmp_path: Path) -> None:
    res = exact_reduce(_chain())
    path = tmp_path / "m.json"
    save_mapping(res.mapping, path)
    assert load_mapping(path)["format"] == res.mapping["format"]
    path.write_text(json.dumps({"format": "other"}), encoding="utf-8")
    with pytest.raises(ValueError, match="not a gtopt exact-reduction"):
        load_mapping(path)
    assert not recover_line_flows(res.mapping, {})


def test_input_case_not_mutated() -> None:
    case = _chain()
    before = json.dumps(case.raw, sort_keys=True)
    exact_reduce(case)
    assert json.dumps(case.raw, sort_keys=True) == before


def test_config_as_dict() -> None:
    d = ExactConfig(protected_line_uids=(3,)).as_dict()
    assert d["mode"] == "exact" and d["protected_line_uids"] == [3]


def test_unresolved_component_bus_is_ignored() -> None:
    case = _case(
        ["g", "m", "d"],
        [_line(1, "g", "m"), _line(2, "m", "d")],
        gens=_GEN,
        dems=[*_DEM, _dem(2, "nowhere")],
    )
    res = exact_reduce(case)
    assert len(res.case.array("line_array")) == 1
    assert res.case.array("demand_array")[1]["bus"] == "nowhere"


def test_mixed_levels_merge_unlimited_parallel() -> None:
    case = _case(
        ["g", "d"],
        [_line(1, "g", "d", cap=None), _line(2, "g", "d", cap=None)],
        gens=_GEN,
        dems=_DEM,
        options={
            "cascade_options": {
                "level_array": [
                    {"model_options": {"use_kirchhoff": False}},
                    {"model_options": {}},
                ]
            }
        },
    )
    res = exact_reduce(case, ExactConfig(antennas=False))
    assert res.summary["rules"]["parallel-merge"] == 1
    limited = _case(
        ["g", "d"],
        [_line(1, "g", "d", cap=None), _line(2, "g", "d", cap=10.0)],
        gens=_GEN,
        dems=_DEM,
        options=case.options,
    )
    res = exact_reduce(limited, ExactConfig(antennas=False))
    assert res.summary["rules"]["parallel-kept-mixed"] == 1


def test_unlimited_series_line_stays_unlimited() -> None:
    chain = _chain(lines=[_line(1, "g", "m", cap=None), _line(2, "m", "d", cap=None)])
    (ln,) = exact_reduce(chain, ExactConfig(antennas=False)).case.array("line_array")
    assert "tmax_ab" not in ln and math.isinf(float(ln.get("tmax_ba", math.inf)))


# ---------------------------------------------------------------------------
# CLI + recovery from an output directory
# ---------------------------------------------------------------------------


def _write(out: Path, stem: str, values: dict[int, list[float]]) -> None:
    rows = [
        {"scenario": 1, "stage": 1, "block": b + 1, "uid": uid, "value": v}
        for uid, series in values.items()
        for b, v in enumerate(series)
    ]
    path = out / f"{stem}.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    write_parquet(pd.DataFrame(rows), path)


def test_cli_exact_reduce_and_recover(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    case = _case(
        ["g", "m", "d", "leaf"],
        [
            _line(1, "g", "m"),
            _line(2, "m", "d"),
            _line(3, "g", "d", 0.4),
            _line(4, "g", "d", 0.4),
            _line(5, "leaf", "d", cap=100.0),
        ],
        gens=[*_GEN, _gen(2, "leaf", 10.0), _gen(3, "leaf", 5.0)],
        dems=[*_DEM, _dem(2, "leaf", 5.0)],
    )
    src = tmp_path / "case.json"
    src.write_text(json.dumps(case.raw), encoding="utf-8")
    with pytest.raises(SystemExit) as exc:
        main(["exact-reduce", str(src), "--protect-bus", "nope"])
    assert exc.value.code == 0
    out_case = tmp_path / "case.exact.json"
    assert out_case.is_file()
    for suffix in (
        "busmap.csv",
        "linemap.csv",
        "aggregator.csv",
        "reducer_config.json",
        "exactmap.json",
    ):
        assert (tmp_path / f"case.exact.{suffix}").is_file()
    summary = json.loads(capsys.readouterr().err)
    assert summary["buses"] == "4 -> 2" and summary["lines"] == "5 -> 1"

    reduced = json.loads(out_case.read_text(encoding="utf-8"))
    (eq,) = reduced["system"]["line_array"]
    run = tmp_path / "run"
    _write(run, "Line/flow_sol", {eq["uid"]: [30.0, -12.0]})
    _write(run, "Generator/generation_sol", {1: [20.0, 0.0], 2: [10.0, 3.0]})
    _write(run, "Demand/load_sol", {1: [30.0, 3.0], 2: [4.0, 1.0]})
    with pytest.raises(SystemExit):
        main(
            [
                "exact-recover",
                str(run),
                "--mapping",
                str(tmp_path / "case.exact.exactmap.json"),
                "-o",
                str(tmp_path / "rec"),
            ]
        )
    rec = pd.read_parquet(tmp_path / "rec" / "Line" / "flow_sol.parquet")
    by_uid = {u: g["value"].to_list() for u, g in rec.groupby("uid")}
    # leaf (bus_a) → d: g2 - d2 (g3 has no output rows: 0)
    assert by_uid[5] == pytest.approx([6.0, 2.0])
    total = np.add(by_uid[1], by_uid[3])
    assert total + np.asarray(by_uid[4]) == pytest.approx([30.0, -12.0])


def test_recover_requires_line_flows(tmp_path: Path) -> None:
    res = exact_reduce(_chain())
    run = tmp_path / "run"
    _write(run, "Generator/generation_sol", {1: [1.0]})
    with pytest.raises(ValueError, match="no Line/flow_sol"):
        recover_exact_flows(res.mapping, run, tmp_path / "rec")
