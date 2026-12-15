# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Line data the reducer reads and writes: unlimited capacity schedules,
the tap ratio in the DC susceptance, exact corridor equivalents and the
transformer / LinDistFlow / shunt fields of the equivalent lines."""

from __future__ import annotations

import copy
import json
import math
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_reduce_network._aggregate import (
    AggregatedLine,
    CorridorRule,
    aggregate_lines,
    same_rx,
    share_capacity,
)
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._line_schedules import aggregate_line_schedules
from gtopt_reduce_network._loop_shifts import full_dc_network
from gtopt_reduce_network._network_map import errors as map_errors
from gtopt_reduce_network._network_map import verify_network_map
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network._topology import (
    LineScheduleResolver,
    _max_scalar,
    build_line_graph,
    line_tap_ratio,
)
from gtopt_reduce_network.main import main
from gtopt_shared.dataframe import to_wide_layout


def _case(
    lines: list[dict[str, Any]],
    buses: tuple[int, ...] = (1, 2),
    options: dict[str, Any] | None = None,
) -> Case:
    case = Case(
        raw={
            "options": options or {},
            "simulation": {},
            "system": {
                "bus_array": [{"uid": u, "name": f"b{u}"} for u in buses],
                "line_array": lines,
                "generator_array": [{"uid": 1, "bus": "b1", "capacity": 500}],
                "demand_array": [{"uid": 1, "bus": f"b{buses[-1]}", "lmax": 100}],
            },
        }
    )
    _index_buses(case)
    return case


# ── unlimited (all-inf) tmax schedules ─────────────────────────────────────


@pytest.mark.parametrize(
    ("value", "expected"),
    [
        (np.asarray([np.inf, np.inf]), math.inf),
        (np.asarray([100.0, np.inf]), math.inf),
        (np.asarray([100.0, np.nan, 50.0]), 100.0),
        (np.asarray([np.nan]), None),
        ([[100.0], [math.inf]], math.inf),
        ([[math.inf, math.inf]], math.inf),
        ([[math.nan, 7.0]], 7.0),
        ([], None),
    ],
)
def test_max_scalar_inf_is_unbounded(value: Any, expected: float | None) -> None:
    assert _max_scalar(value) == expected


def test_all_inf_tmax_schedule_reads_unbounded(tmp_path: Path) -> None:
    line_dir = tmp_path / "Line"
    line_dir.mkdir()
    df = pd.DataFrame({"stage": [1, 2], "block": [1, 2], "uid:1": [np.inf, np.inf]})
    df.to_parquet(line_dir / "tmax_ab.parquet", index=False)
    case = _case(
        [
            {
                "uid": 1,
                "bus_a": "b1",
                "bus_b": "b2",
                "reactance": 0.1,
                "tmax_ab": "tmax_ab",
                "tmax_ba": 50.0,
            }
        ]
    )
    graph = build_line_graph(case, schedules=LineScheduleResolver(line_dir))
    assert graph.line_fab[0] == math.inf  # was 0 MW
    assert graph.line_fba[0] == pytest.approx(50.0)


# ── the tap ratio in the DC susceptance ────────────────────────────────────


def test_line_graph_applies_tap_ratio() -> None:
    """gtopt's x_τ = τ · X / V²: τ = 1.05 scales the graph reactance;
    a missing, non-positive or neutral tap is 1."""
    case = _case(
        [
            {"uid": 1, "bus_a": "b1", "bus_b": "b2", "reactance": 0.1},
            {
                "uid": 2,
                "bus_a": "b1",
                "bus_b": "b2",
                "reactance": 0.1,
                "tap_ratio": 1.05,
            },
            {"uid": 3, "bus_a": "b1", "bus_b": "b2", "reactance": 0.1, "tap_ratio": 0},
        ]
    )
    graph = build_line_graph(case)
    assert graph.line_x == pytest.approx([10.0, 10.5, 10.0])


def test_line_graph_scheduled_tap_ratio(tmp_path: Path) -> None:
    line_dir = tmp_path / "Line"
    line_dir.mkdir()
    pd.DataFrame({"stage": [1, 2], "uid:1": [1.1, 0.9]}).to_parquet(
        line_dir / "tap_ratio.parquet", index=False
    )
    case = _case(
        [
            {
                "uid": 1,
                "bus_a": "b1",
                "bus_b": "b2",
                "reactance": 0.1,
                "tap_ratio": "tap_ratio",
            }
        ]
    )
    graph = build_line_graph(case, schedules=LineScheduleResolver(line_dir))
    assert graph.line_x == pytest.approx([10.0])  # mean τ = 1.0
    assert line_tap_ratio({"tap_ratio": "tap_ratio"}) == 1.0  # unresolved


def test_loop_shift_dc_model_applies_the_tap_once() -> None:
    case = _case(
        [
            {
                "uid": 1,
                "bus_a": "b1",
                "bus_b": "b2",
                "reactance": 0.1,
                "tap_ratio": 2.0,
            }
        ]
    )
    net, _ = full_dc_network(case)
    # B = V² / (τ X) = 1 / (2 · 0.1) = 5 MW/rad
    assert net.b_mw == pytest.approx([5.0])


def test_schedule_fold_applies_the_tap(tmp_path: Path) -> None:
    """Reactance schedule of an equivalent: τ · X per stage (V = 1)."""
    line_dir = tmp_path / "Line"
    line_dir.mkdir()
    pd.DataFrame({"stage": [1, 2], "uid:1": [0.1, 0.2]}).to_parquet(
        line_dir / "reactance.parquet", index=False
    )
    out = aggregate_line_schedules(
        case_dir=tmp_path,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[
            AggregatedLine(
                uid=9,
                name="agg",
                bus_a_uid=1,
                bus_b_uid=2,
                reactance=0.1,
                resistance=0.0,
                tmax_ab=100.0,
                tmax_ba=100.0,
                absorbed=[1],
            )
        ],
        original_line_array=[
            {"uid": 1, "reactance": "reactance", "tap_ratio": 1.5, "tmax_ab": 1}
        ],
    )
    assert out["reactance"] == "reactance_t"
    df = to_wide_layout(pd.read_parquet(line_dir / "reactance_t.parquet"))
    assert df is not None
    # written with V = 10: X_eq / 100 = τ · X
    assert (df["uid:9"] / 100.0).tolist() == pytest.approx([0.15, 0.3])


def _tap_triangle() -> dict[str, Any]:
    """b1 (20 $/MWh) feeds a 300 MW load at b3 through l13 (X = 1) and the
    path b1 ─ l12 (transformer, X = 1, τ = 3) ─ b2 ─ l23 (X = 1) ─ b3;
    l13 limited to 160 MW, b2 has an 80 $/MWh unit.  The flow split, and
    so the cost, depends on τ."""
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "demand_fail_cost": 1000,
                "scale_objective": 1,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1, "active": 1}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "tap_triangle",
            "bus_array": [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "g1",
                    "bus": "b1",
                    "pmax": 1000,
                    "gcost": 20,
                    "capacity": 1000,
                },
                {
                    "uid": 2,
                    "name": "g2",
                    "bus": "b2",
                    "pmax": 1000,
                    "gcost": 80,
                    "capacity": 1000,
                },
            ],  # fmt: skip
            "demand_array": [{"uid": 1, "name": "d3", "bus": "b3", "lmax": [[300.0]]}],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l12",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "reactance": 1.0,
                    "tap_ratio": 3.0,
                    "type": "transformer",
                    "tmax_ab": 1000.0,
                    "tmax_ba": 1000.0,
                },
                {
                    "uid": 2,
                    "name": "l23",
                    "bus_a": "b2",
                    "bus_b": "b3",
                    "reactance": 1.0,
                    "tmax_ab": 1000.0,
                    "tmax_ba": 1000.0,
                },
                {
                    "uid": 3,
                    "name": "l13",
                    "bus_a": "b1",
                    "bus_b": "b3",
                    "reactance": 1.0,
                    "tmax_ab": 160.0,
                    "tmax_ba": 160.0,
                },
            ],  # fmt: skip
        },
    }


def _gtopt_bin() -> str | None:
    explicit = os.environ.get("GTOPT_BIN")
    if explicit and Path(explicit).exists():
        return explicit
    return shutil.which("gtopt")


def _gtopt_obj(gtopt: str, raw: dict[str, Any], work: Path) -> float:
    work.mkdir()
    path = work / "case.json"
    path.write_text(json.dumps(raw), encoding="utf-8")
    subprocess.run(
        [gtopt, str(path), "-d", str(work / "out"), "--solver", "highs"],
        check=True,
        cwd=work,
        capture_output=True,
        timeout=120,
    )
    return float(pd.read_csv(work / "out" / "solution.csv")["obj_value"].iloc[0])


@pytest.mark.integration
def test_gtopt_tapped_transformer_reduced_equals_full(tmp_path: Path) -> None:
    gtopt = _gtopt_bin()
    if gtopt is None:
        pytest.skip("GTOPT_BIN not set and `gtopt` not on PATH")
    raw = _tap_triangle()
    case = Case(raw=copy.deepcopy(raw))
    _index_buses(case)
    reduced = reduce_case(case, ReduceConfig(target_buses=3)).case.raw
    obj_full = _gtopt_obj(gtopt, raw, tmp_path / "full")
    obj_red = _gtopt_obj(gtopt, reduced, tmp_path / "red")
    no_tap = copy.deepcopy(raw)
    del no_tap["system"]["line_array"][0]["tap_ratio"]
    obj_no_tap = _gtopt_obj(gtopt, no_tap, tmp_path / "no_tap")
    assert obj_red == pytest.approx(obj_full, rel=1e-7)
    assert abs(obj_no_tap - obj_full) > 1.0  # the tap matters here


# ── corridor stage: susceptance-share capacity, LinDistFlow r/x classes ────


def _corridor(
    r: tuple[float, float] = (0.0, 0.0),
    capacity: str = "share",
    require_equal_rx: bool = False,
) -> list[AggregatedLine]:
    """Two members between clusters {1, 3} and {2, 4}: l10 b1→b2
    (x = 1, 100 MW), l11 b4→b3 written backwards (x = 3, 90 / 20 MW)."""
    agg, _ = aggregate_lines(
        [10, 11],
        [1, 4],
        [2, 3],
        [1.0, 3.0],
        list(r),
        [100.0, 90.0],
        [100.0, 20.0],
        {1: 1, 3: 1, 2: 2, 4: 2},
        corridor=CorridorRule(capacity=capacity, require_equal_rx=require_equal_rx),
    )
    return agg


def test_corridor_share_capacity_different_end_buses() -> None:
    """Shares 3/4 and 1/4: A→B = min(100 · 4/3, 20 · 4) = 80 (l11 runs
    B→A, so its tmax_ba feeds A→B); B→A = min(133.3, 360) = 133.3."""
    eq = _corridor()[0]
    assert eq.reactance == pytest.approx(0.75)
    assert eq.tmax_ab == pytest.approx(80.0)
    assert eq.tmax_ba == pytest.approx(400.0 / 3.0)
    summed = _corridor(capacity="sum")[0]
    assert (summed.tmax_ab, summed.tmax_ba) == pytest.approx((120.0, 190.0))


def test_corridor_ldf_keeps_unequal_rx_apart(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level("INFO", logger="gtopt_reduce_network._aggregate"):
        eqs = _corridor(r=(0.1, 0.9), require_equal_rx=True)
    assert [e.absorbed for e in eqs] == [[10], [11]]
    assert [e.name for e in eqs] == ["agg_1_2", "agg_1_2_2"]
    assert eqs[0].tmax_ab == pytest.approx(100.0)  # one member: its own
    assert eqs[1].tmax_ab == pytest.approx(20.0)
    assert len({e.uid for e in eqs}) == 2
    assert "differ in r/x" in caplog.text
    merged_set = _corridor(r=(0.1, 0.3), require_equal_rx=True)  # r/x = 0.1
    assert len(merged_set) == 1
    merged = merged_set[0]
    assert merged.resistance == pytest.approx(0.1 * 0.75)


def test_corridor_rule_validation() -> None:
    with pytest.raises(ValueError, match="corridor_capacity"):
        CorridorRule(capacity="max")
    with pytest.raises(ValueError, match="corridor_capacity"):
        ReduceConfig(target_buses=2, corridor_capacity="max")
    assert ReduceConfig(target_buses=2).as_dict()["corridor_capacity"] == "share"


def test_share_capacity_helpers() -> None:
    assert share_capacity([50.0, 30.0, 999.0], [0.0, 0.0, 1.0]) == 80.0  # ties
    assert share_capacity([math.inf, 40.0], [1.0, 1.0]) == pytest.approx(80.0)
    assert share_capacity([math.inf, math.inf], [1.0, 2.0]) == math.inf
    assert same_rx(0.0, 1.0, 0.0, 2.0)
    assert not same_rx(0.0, 0.0, 0.0, 1.0)  # a tie matches nothing


def test_corridor_schedule_uses_share(tmp_path: Path) -> None:
    """Corridor tmax schedule: share rule per row (equal X: 2 · min)."""
    line_dir = tmp_path / "Line"
    line_dir.mkdir()
    pd.DataFrame(
        {
            "stage": [1, 1],
            "block": [1, 2],
            "uid:1": [100.0, 10.0],
            "uid:2": [30.0, 50.0],
        }
    ).to_parquet(line_dir / "tmax_ab.parquet", index=False)
    eq = AggregatedLine(
        uid=9,
        name="agg",
        bus_a_uid=1,
        bus_b_uid=2,
        reactance=0.05,
        resistance=0.0,
        tmax_ab=60.0,
        tmax_ba=60.0,
        absorbed=[1, 2],
    )
    lines = [
        {"uid": u, "reactance": 0.1, "tmax_ab": "tmax_ab", "tmax_ba": 80.0}
        for u in (1, 2)
    ]
    for rule, want in (("share", [60.0, 20.0]), ("sum", [130.0, 60.0])):
        aggregate_line_schedules(
            case_dir=tmp_path,
            input_directory=".",
            reduced_tag=rule,
            aggregated_lines=[eq],
            original_line_array=lines,
            corridor_capacity=rule,
        )
        df = to_wide_layout(pd.read_parquet(line_dir / f"tmax_ab_{rule}.parquet"))
        assert df is not None
        assert df.sort_values("block")["uid:9"].tolist() == pytest.approx(want)


def test_network_map_a3_follows_the_corridor_rule() -> None:
    """The A3 check of verify_network_map expects the share limit (or the
    sum under ``sum``) and flags the other value."""
    raw = _two_bus_case_lines([(1, 1.0, 100.0), (2, 2.0, 100.0)])
    for rule, want in (("share", 150.0), ("sum", 200.0)):
        case = Case(raw=copy.deepcopy(raw))
        _index_buses(case)
        res = reduce_case(
            case,
            ReduceConfig(
                target_buses=2, skip_local_simplify=True, corridor_capacity=rule
            ),
        )
        (line,) = res.case.array("line_array")
        assert line["tmax_ab"] == pytest.approx(want)
        args = (case, res.case, res.busmap, res.linemap, res.aggregator)
        assert not map_errors(verify_network_map(*args, corridor_capacity=rule))
        other = "sum" if rule == "share" else "share"
        bad = map_errors(verify_network_map(*args, corridor_capacity=other))
        assert [i.rule for i in bad] == ["A3", "A3"]


def _two_bus_case_lines(lines: list[tuple[int, float, float]]) -> dict[str, Any]:
    raw = _tap_triangle()
    raw["system"]["bus_array"] = [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}]
    raw["system"]["generator_array"][1]["bus"] = "b2"
    raw["system"]["demand_array"][0]["bus"] = "b2"
    raw["system"]["demand_array"][0]["lmax"] = [[400.0]]
    raw["system"]["line_array"] = [
        {
            "uid": uid,
            "name": f"l{uid}",
            "bus_a": "b1",
            "bus_b": "b2",
            "reactance": x,
            "tmax_ab": cap,
            "tmax_ba": cap,
        }
        for uid, x, cap in lines
    ]
    return raw


def test_cli_corridor_capacity_flag(tmp_path: Path) -> None:
    path = tmp_path / "c.json"
    path.write_text(
        json.dumps(_two_bus_case_lines([(1, 1.0, 100.0), (2, 2.0, 100.0)])),
        encoding="utf-8",
    )
    out = tmp_path / "red.json"
    with pytest.raises(SystemExit) as excinfo:
        main(
            [
                "reduce",
                str(path),
                "-K",
                "2",
                "-o",
                str(out),
                "--skip-local-simplify",
                "--corridor-capacity",
                "sum",
            ]
        )
    assert excinfo.value.code == 0
    (line,) = json.loads(out.read_text())["system"]["line_array"]
    assert line["tmax_ab"] == pytest.approx(200.0)


@pytest.mark.integration
def test_gtopt_corridor_of_true_parallels_equals_full(tmp_path: Path) -> None:
    """Without local simplify the corridor stage merges the two parallels
    (x = 1, 2; 100 MW each) between single-bus clusters: the share rule is
    exact there, so gtopt (HiGHS) gives the full objective."""
    gtopt = _gtopt_bin()
    if gtopt is None:
        pytest.skip("GTOPT_BIN not set and `gtopt` not on PATH")
    raw = _two_bus_case_lines([(1, 1.0, 100.0), (2, 2.0, 100.0)])
    case = Case(raw=copy.deepcopy(raw))
    _index_buses(case)
    reduced = reduce_case(
        case, ReduceConfig(target_buses=2, skip_local_simplify=True)
    ).case.raw
    assert _gtopt_obj(gtopt, reduced, tmp_path / "red") == pytest.approx(
        _gtopt_obj(gtopt, raw, tmp_path / "full"), rel=1e-7
    )


# ── equivalents never drop tap / phase-shift / LinDistFlow / shunt data ────


def _identity_case(special: dict[str, Any]) -> Case:
    """b1 ═ l1 (plain), l2 (special) ═ b2 ── l3 ── b3 (load)."""
    raw = _tap_triangle()
    raw["system"]["line_array"] = [
        {"uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2", "reactance": 0.1,
         "tmax_ab": 100.0, "tmax_ba": 100.0},
        {"uid": 2, "name": "l2", "bus_a": "b1", "bus_b": "b2", "reactance": 0.1,
         "voltage": 220.0, "tmax_ab": 100.0, "tmax_ba": 100.0, **special},
        {"uid": 3, "name": "l3", "bus_a": "b2", "bus_b": "b3", "reactance": 0.1,
         "tmax_ab": 500.0, "tmax_ba": 500.0},
    ]  # fmt: skip
    case = Case(raw=raw)
    _index_buses(case)
    return case


@pytest.mark.parametrize(
    "special",
    [
        {"tap_ratio": 1.05},
        {"phase_shift_deg": -5.0},
        {
            "phase_shift_mode": "controllable",
            "phase_shift_min_deg": -10.0,
            "phase_shift_max_deg": 10.0,
        },
        {"tap_ratio_min": 0.9, "tap_ratio_max": 1.1, "tap_steps": 16},
        {"shunt_q": 3.0},
        {"smax": 120.0},
        {"switchable": True},
        {"ldf_ploss_a": 0.01, "ldf_rating_factor": 0.95},
    ],  # fmt: skip
)
def test_line_with_uncarriable_data_keeps_its_identity(special: dict[str, Any]) -> None:
    case = _identity_case(special)
    res = reduce_case(case, ReduceConfig(target_buses=3))
    by_uid = {int(ln["uid"]): ln for ln in res.case.array("line_array")}
    assert res.kept_line_uids == [2]
    kept = by_uid[2]
    original = case.array("line_array")[1]
    assert kept == {**original, "bus_a": "b1", "bus_b": "b2"}
    # the plain parallel l1 is an equivalent of its own (not merged with l2)
    assert not any(r.rule == "parallel-merge" for r in res.linemap)
    assert any(eq.absorbed == [1] for eq in res.aggregated_lines)
    assert not any(2 in eq.absorbed for eq in res.aggregated_lines)
    args = (case, res.case, res.busmap, res.linemap, res.aggregator)
    assert not map_errors(verify_network_map(*args))


def test_line_with_uncarriable_data_inside_a_cluster_is_reported(
    caplog: pytest.LogCaptureFixture,
) -> None:
    case = _identity_case({"tap_ratio": 1.05})
    with caplog.at_level("WARNING", logger="gtopt_reduce_network._reduce"):
        res = reduce_case(case, ReduceConfig(target_buses=2))
    if res.kept_line_uids:  # b1, b2 in different clusters: kept instead
        pytest.fail(f"expected b1 and b2 in one cluster, kept {res.kept_line_uids}")
    assert "vanish with it" in caplog.text
    rows = [r for r in res.linemap if r.original_line_uid == 2]
    assert [(r.equivalent_line_uid, r.rule) for r in rows] == [(None, "intra-cluster")]
    assert 2 not in {int(ln["uid"]) for ln in res.case.array("line_array")}


def test_kept_line_keeps_its_schedule_stems(tmp_path: Path) -> None:
    """A kept line keeps its uid, so its stems keep pointing at the
    original schedules (which carry its column)."""
    line_dir = tmp_path / "Line"
    line_dir.mkdir()
    pd.DataFrame({"stage": [1], "uid:2": [1.02]}).to_parquet(
        line_dir / "tap_ratio.parquet", index=False
    )
    pd.DataFrame(
        {"stage": [1], "block": [1], "uid:1": [80.0], "uid:2": [90.0]}
    ).to_parquet(line_dir / "tmax_ab.parquet", index=False)
    case = _identity_case({"tap_ratio": "tap_ratio", "tmax_ab": "tmax_ab"})
    case.array("line_array")[0]["tmax_ab"] = "tmax_ab"
    res = reduce_case(
        case,
        ReduceConfig(target_buses=3, parquet_case_dir=str(tmp_path), reduced_tag="r"),
    )
    by_uid = {int(ln["uid"]): ln for ln in res.case.array("line_array")}
    assert by_uid[2]["tap_ratio"] == "tap_ratio"
    assert by_uid[2]["tmax_ab"] == "tmax_ab"
    (eq,) = [e for e in res.aggregated_lines if e.absorbed == [1]]
    assert by_uid[eq.uid]["tmax_ab"] == "tmax_ab_r"


@pytest.mark.integration
def test_gtopt_phase_shifter_reduced_equals_full(tmp_path: Path) -> None:
    """The τ-triangle with a −20° phase shifter instead of the tap: the
    reduced case keeps the shifter and gives the full objective."""
    gtopt = _gtopt_bin()
    if gtopt is None:
        pytest.skip("GTOPT_BIN not set and `gtopt` not on PATH")
    raw = _tap_triangle()
    shifter = raw["system"]["line_array"][0]
    del shifter["tap_ratio"]
    shifter["phase_shift_deg"] = -20.0
    case = Case(raw=copy.deepcopy(raw))
    _index_buses(case)
    res = reduce_case(case, ReduceConfig(target_buses=3))
    assert res.kept_line_uids == [1]
    obj_full = _gtopt_obj(gtopt, raw, tmp_path / "full")
    obj_red = _gtopt_obj(gtopt, res.case.raw, tmp_path / "red")
    no_shift = copy.deepcopy(raw)
    del no_shift["system"]["line_array"][0]["phase_shift_deg"]
    obj_no_shift = _gtopt_obj(gtopt, no_shift, tmp_path / "no_shift")
    assert obj_red == pytest.approx(obj_full, rel=1e-7)
    assert abs(obj_no_shift - obj_full) > 1.0  # the shift matters here
