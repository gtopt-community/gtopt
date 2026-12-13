# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Perfect-operation screen of hydro rules (gtopt_shared.rules_screen).

Synthetic cases: 2 stages x 2 blocks of 1000 h, fcr = 0.001 hm3 per
m3/s.h, so 1 m3/s over one block is 1 hm3.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_shared.rules_screen import (
    ScreenCase,
    ScreenResult,
    nearest_reservoir,
    own_release,
    reach_volume,
    screen_flow_floor,
    screen_volume_floor,
    tank,
)

_FCR = 0.001


def _sim(n_scen: int = 2) -> dict[str, Any]:
    return {
        "block_array": [{"uid": b + 1, "duration": 1000.0} for b in range(4)],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2},
            {"uid": 2, "first_block": 2, "count_block": 2},
        ],
        "scenario_array": [{"uid": s + 1} for s in range(n_scen)],
    }


def _write_inflows(root: Path, inflows: dict[int, list[list[float]]]) -> None:
    """``{flow uid: [[block values] per scenario]}`` -> Flow/discharge."""
    rows = []
    for uid, per_scen in inflows.items():
        for s, values in enumerate(per_scen):
            for b, v in enumerate(values):
                rows.append((s + 1, b // 2 + 1, b + 1, uid, float(v)))
    (root / "Flow").mkdir(parents=True, exist_ok=True)
    pd.DataFrame(
        rows, columns=["scenario", "stage", "block", "uid", "value"]
    ).to_parquet(root / "Flow" / "discharge.parquet")


def _reservoir(name: str, uid: int, **kw: Any) -> dict[str, Any]:
    out = {
        "uid": uid,
        "name": name,
        "junction": name,
        "eini": 0.0,
        "emax": 100.0,
        "flow_conversion_rate": _FCR,
    }
    out.update(kw)
    return out


def _chain_case(tmp_path: Path, **res_kw: Any) -> ScreenCase:
    """R --turbine--> J, inflow at R (scen 1: 10, scen 2: 2 m3/s), 1 at J."""
    _write_inflows(tmp_path, {1: [[10.0] * 4, [2.0] * 4], 2: [[1.0] * 4, [1.0] * 4]})
    planning = {
        "simulation": _sim(),
        "system": {
            "junction_array": [{"name": "R"}, {"name": "J"}],
            "turbine_array": [{"name": "T", "junction_a": "R", "junction_b": "J"}],
            "reservoir_array": [_reservoir("R", 1, **res_kw)],
            "flow_array": [
                {"uid": 1, "junction": "R", "discharge": "discharge"},
                {"uid": 2, "junction": "J", "discharge": "discharge"},
            ],
        },
    }
    return ScreenCase(planning, tmp_path)


def test_screen_result_properties() -> None:
    res = ScreenResult(rule=np.array([1.0, 2.0]), deliverable=np.array([1.0, 1.5]))
    assert res.clipped
    assert res.max_gap == pytest.approx(0.5)
    assert res.clipped_positions() == [1]
    empty = ScreenResult(rule=np.array([]), deliverable=np.array([]))
    assert not empty.clipped and empty.max_gap == 0.0


def test_case_shape_and_upstream(tmp_path: Path) -> None:
    case = _chain_case(tmp_path)
    assert case.num_blocks == 4 and case.num_stages == 2
    assert case.scenario_uids == [1, 2]
    assert case.upstream("J") == {"J", "R"}
    assert case.upstream("R") == {"R"}
    assert [r["name"] for r in case.reservoirs_at({"J", "R"})] == ["R"]
    q = case.inflow({"R", "J"})
    assert q.shape == (2, 4)
    assert q[0, 0] == pytest.approx(11.0) and q[1, 3] == pytest.approx(3.0)


def test_reach_volume_stores_and_spills(tmp_path: Path) -> None:
    case = _chain_case(tmp_path, emax=25.0)
    reach = reach_volume(case, "R")
    # scen 1: 10 hm3 per block, capped at 25; scen 2: 2 per block
    assert reach[0].tolist() == pytest.approx([20.0, 25.0])
    assert reach[1].tolist() == pytest.approx([4.0, 8.0])


def test_volume_floor_clipped_to_driest(tmp_path: Path) -> None:
    case = _chain_case(tmp_path)
    res = screen_volume_floor(case, "R", [3.0, 10.0])
    assert res.deliverable.tolist() == pytest.approx([3.0, 8.0])
    assert res.worst == {1: 2}
    ok = screen_volume_floor(case, "R", [3.0, 5.0])
    assert not ok.clipped


def test_volume_floor_with_forced_release_and_seepage(tmp_path: Path) -> None:
    case = _chain_case(tmp_path)
    release = np.full((2, 4), 1.0)
    res = screen_volume_floor(case, "R", [0.0, 8.0], forced_release=release)
    assert res.deliverable[1] == pytest.approx(4.0)  # scen 2: (2 - 1) x 4
    case.system["reservoir_seepage_array"] = [
        {"reservoir": "R", "segments": [{"constant": 1.0, "slope": 0.0}]},
    ]
    assert case.seepage(case.reservoirs["R"]) == (1.0, 0.0)
    seep = screen_volume_floor(case, "R", [0.0, 8.0])
    assert seep.deliverable[1] == pytest.approx(4.0)


def test_hard_emin_above_reach_is_seen(tmp_path: Path) -> None:
    case = _chain_case(tmp_path, eini=0.0, emin=6.0)
    res = screen_volume_floor(case, "R", [6.0, 6.0])
    assert res.deliverable.tolist() == pytest.approx([4.0, 6.0])


def test_flow_floor_without_storage(tmp_path: Path) -> None:
    _write_inflows(tmp_path, {1: [[3.0, 5.0, 1.0, 4.0]]})
    planning = {
        "simulation": _sim(1),
        "system": {
            "flow_array": [{"uid": 1, "junction": "J", "discharge": "discharge"}],
        },
    }
    case = ScreenCase(planning, tmp_path)
    res = screen_flow_floor(case, "J", [2.0, 2.0, 2.0, 2.0])
    assert res.deliverable.tolist() == pytest.approx([2.0, 2.0, 1.0, 2.0])
    assert res.worst == {2: 1}


def test_flow_floor_supported_by_storage(tmp_path: Path) -> None:
    case = _chain_case(tmp_path, eini=4.0, emin=1.0)
    # scen 2 gives 3 m3/s at J; a 4 m3/s floor needs 1 hm3 per block from
    # the 3 hm3 above emin: the 4th block is short by 1.
    res = screen_flow_floor(case, "J", [4.0] * 4)
    assert res.deliverable.tolist() == pytest.approx([4.0, 4.0, 4.0, 3.0])
    floor = {"R": np.full(4, 2.0)}
    tighter = screen_flow_floor(case, "J", [4.0] * 4, tank_floor=floor)
    assert tighter.deliverable.tolist() == pytest.approx([4.0, 4.0, 3.0, 3.0])


def test_tank_aggregates(tmp_path: Path) -> None:
    case = _chain_case(tmp_path, eini=4.0, emin=[1.0, 2.0])
    eini, emin, emax, fcr, names = tank(case, {"R", "J"}, {})
    assert eini == 4.0 and names == ["R"] and fcr == _FCR
    assert emin.tolist() == pytest.approx([1.0, 1.0, 2.0, 2.0])
    assert emax.tolist() == pytest.approx([100.0] * 4)


def _two_reservoirs(tmp_path: Path, parallel: bool) -> ScreenCase:
    _write_inflows(tmp_path, {1: [[5.0] * 4], 2: [[1.0] * 4], 3: [[1.0] * 4]})
    arcs = (
        [
            {"junction_a": "A", "junction_b": "J"},
            {"junction_a": "B", "junction_b": "J"},
        ]
        if parallel
        else [
            {"junction_a": "A", "junction_b": "B"},
            {"junction_a": "B", "junction_b": "J"},
        ]
    )
    planning = {
        "simulation": _sim(1),
        "system": {
            "waterway_array": arcs,
            "reservoir_array": [
                _reservoir("A", 1, eini=50.0),
                _reservoir("B", 2, eini=0.0, emax=10.0, spill_junction="J"),
            ],
            "flow_array": [
                {"uid": 1, "junction": "A", "discharge": "discharge"},
                {"uid": 2, "junction": "B", "discharge": "discharge"},
                {"uid": 3, "junction": "J", "discharge": "discharge"},
            ],
        },
    }
    return ScreenCase(planning, tmp_path)


def test_nearest_reservoir_and_release(tmp_path: Path) -> None:
    case = _two_reservoirs(tmp_path, parallel=False)
    assert nearest_reservoir(case, "J") == "B"
    assert nearest_reservoir(case, "B") == "B"
    rel = own_release(case, "B", "J", np.full(4, 4.0))
    assert rel is not None and rel.tolist() == [[3.0] * 4]  # 4 - 1 at J
    assert own_release(case, "A", "J", np.full(4, 4.0)) is None
    # B is fed by A's inflow (5 + 1 per block) and by A's storage: full
    # (10) from the first block on.
    assert reach_volume(case, "B")[0].tolist() == pytest.approx([10.0, 10.0])


def test_nearest_reservoir_parallel_is_ambiguous(tmp_path: Path) -> None:
    case = _two_reservoirs(tmp_path, parallel=True)
    assert nearest_reservoir(case, "J") is None
    lonely = ScreenCase({"simulation": _sim(1), "system": {}}, tmp_path)
    assert nearest_reservoir(lonely, "J") is None


def test_value_shapes(tmp_path: Path) -> None:
    (tmp_path / "Reservoir").mkdir()
    wide = pd.DataFrame({"stage": [1, 2], "uid:7": [3.0, 4.0]})
    wide.to_csv(tmp_path / "Reservoir" / "emin.csv", index=False)
    case = ScreenCase({"simulation": _sim(1), "system": {}}, tmp_path)
    kw: dict[str, Any] = {"scenario": 1, "block_pos": 3}
    assert case.value("Reservoir", None, 7, default=9.0, **kw) == 9.0
    assert case.value("Reservoir", True, 7, **kw) == 1.0
    assert case.value("Reservoir", 2.5, 7, **kw) == 2.5
    assert case.value("Reservoir", [1.0, 2.0], 7, **kw) == 2.0
    assert case.value("Reservoir", [], 7, default=5.0, **kw) == 5.0
    assert case.value("Reservoir", [[1.0], [2.0, 3.0, 4.0, 6.0]], 7, **kw) == 6.0
    assert case.value("Reservoir", [[]], 7, default=8.0, **kw) == 8.0
    assert case.value("Reservoir", "emin", 7, **kw) == 4.0
    assert case.value("Reservoir", "missing", 7, default=1.5, **kw) == 1.5


def test_value_long_parquet_stage_only(tmp_path: Path) -> None:
    (tmp_path / "Generator").mkdir()
    pd.DataFrame({"stage": [1, 2], "uid": [3, 3], "value": [1.0, 2.0]}).to_parquet(
        tmp_path / "Generator" / "pmin.parquet"
    )
    case = ScreenCase({"simulation": _sim(1), "system": {}}, tmp_path)
    series = case.series("Generator", "pmin", 3, scenario=1)
    assert series.tolist() == [1.0, 1.0, 2.0, 2.0]


def test_seepage_scalar_and_none(tmp_path: Path) -> None:
    case = _chain_case(tmp_path)
    assert case.seepage(case.reservoirs["R"]) == (0.0, 0.0)
    case.system["reservoir_seepage_array"] = [
        "bogus",
        {"reservoir": "R", "constant": 0.5, "slope": 0.01},
        {"reservoir": "R", "segments": [{"constant": None, "slope": None}]},
    ]
    assert case.seepage(case.reservoirs["R"]) == pytest.approx((0.5, 0.01))


def _spill_case(tmp_path: Path, spill_to: str) -> ScreenCase:
    """Small full reservoir U spills to *spill_to*; floor at R's outlet.

    U (eini = emax = 4 hm3, no turbine) has 3 m3/s of inflow; R is a
    run-of-river junction with 1 m3/s of its own that discharges to J.
    """
    _write_inflows(tmp_path, {1: [[3.0] * 4], 2: [[1.0] * 4]})
    planning = {
        "simulation": _sim(1),
        "system": {
            "junction_array": [{"name": n} for n in ("U", "R", "J", "SINK")],
            "turbine_array": [{"name": "T", "junction_a": "R", "junction_b": "J"}],
            "reservoir_array": [
                _reservoir("U", 1, eini=4.0, emax=4.0, spill_junction=spill_to)
            ],
            "flow_array": [
                {"uid": 1, "junction": "U", "discharge": "discharge"},
                {"uid": 2, "junction": "R", "discharge": "discharge"},
            ],
        },
    }
    return ScreenCase(planning, tmp_path)


def test_flow_floor_counts_upstream_spill(tmp_path: Path) -> None:
    # spill of the small upstream reservoir reaches R: 3 + 1 m3/s, plus
    # U's 4 hm3 above emin (the screen's upstream tank)
    case = _spill_case(tmp_path, "R")
    assert case.reservoir_at("U") is not None and case.reservoir_at("R") is None
    res = screen_flow_floor(case, "R", [4.0] * 4)
    assert not res.clipped
    # spill to the sink never reaches R: only R's own 1 m3/s
    sink = _spill_case(tmp_path, "SINK")
    res = screen_flow_floor(sink, "R", [4.0] * 4)
    assert res.deliverable.tolist() == pytest.approx([1.0] * 4)
