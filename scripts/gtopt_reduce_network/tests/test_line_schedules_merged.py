# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Line schedules of equivalents built from local-simplify merges.

Local simplify folds a series chain (degree-2 elimination) or a parallel
pair into a *synthetic* line uid.  The corridor equivalent then lists that
synthetic uid in ``AggregatedLine.absorbed``; the schedule aggregator must
trace it back to the original lines (and to how they were combined:
series = min capacity / summed impedance / all active, parallel = gated
capacity sum / parallel impedance / any active) instead of finding no
``uid:<synthetic>`` column and no JSON scalar for it.  Missing data is an
error, never a silent 0.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._line_schedules import aggregate_line_schedules
from gtopt_reduce_network._local_simplify import MergeNode, simplify_local
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network._topology import build_line_graph
from gtopt_shared.dataframe import to_wide_layout

# two stages, two blocks each
_STAGES = [1, 1, 2, 2]
_BLOCKS = [1, 2, 3, 4]


def _read_wide(path: Path) -> pd.DataFrame:
    """Reducer outputs are long on disk; the checks read them wide."""
    wide = to_wide_layout(pd.read_parquet(path))
    assert wide is not None, f"{path.name} is not a long field table"
    return wide


def _case(buses: list[int], lines: list[dict[str, Any]], gen: int, load: int) -> Case:
    case = Case(
        raw={
            "options": {},
            "simulation": {},
            "system": {
                "bus_array": [{"uid": u, "name": f"b{u}"} for u in buses],
                "line_array": lines,
                "generator_array": [{"uid": 1, "bus": f"b{gen}", "capacity": 500}],
                "demand_array": [{"uid": 1, "bus": f"b{load}", "lmax": 100}],
            },
        }
    )
    _index_buses(case)
    return case


def _ln(uid: int, a: int, b: int, **kw: Any) -> dict[str, Any]:
    out: dict[str, Any] = {
        "uid": uid,
        "name": f"l{uid}",
        "bus_a": f"b{a}",
        "bus_b": f"b{b}",
        "reactance": 0.1,
        "tmax_ab": "tmax_ab",
        "tmax_ba": "tmax_ba",
    }
    out.update(kw)
    return out


def _write_sb(path: Path, cols: dict[int, list[float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame({"stage": _STAGES, "block": _BLOCKS})
    for uid, vals in cols.items():
        df[f"uid:{uid}"] = np.asarray(vals, dtype=float)
    df.to_parquet(path, index=False)


def _write_stage(path: Path, cols: dict[int, list[float]], dtype: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame({"stage": [1, 2]})
    for uid, vals in cols.items():
        df[f"uid:{uid}"] = np.asarray(vals, dtype=dtype)
    df.to_parquet(path, index=False)


def _reduce(case: Case, case_dir: Path, target: int):
    return reduce_case(
        case,
        ReduceConfig(
            target_buses=target, parquet_case_dir=str(case_dir), reduced_tag="red"
        ),
    )


def _col(case_dir: Path, field: str, uid: int) -> list[float]:
    df = _read_wide(case_dir / "Line" / f"{field}_red.parquet")
    return df.sort_values("block")[f"uid:{uid}"].tolist()


# ── series merge (degree-2 elimination) ────────────────────────────────────


def _series_case() -> Case:
    """b1 (gen) ── l1 ── b2 (bare) ── l2 ── b3 (load); l2 is written b3→b2,
    so its tmax_ab is the b3→b1 direction of the chain."""
    return _case(
        [1, 2, 3],
        [_ln(1, 1, 2), _ln(2, 3, 2)],
        gen=1,
        load=3,
    )


def test_series_merged_tmax_is_min_of_members(tmp_path: Path) -> None:
    _write_sb(
        tmp_path / "Line" / "tmax_ab.parquet",
        {1: [100, 90, 80, 70], 2: [10, 20, 30, 40]},
    )
    _write_sb(
        tmp_path / "Line" / "tmax_ba.parquet",
        {1: [55, 65, 75, 85], 2: [60, 95, 60, 60]},
    )
    result = _reduce(_series_case(), tmp_path, target=2)
    assert result.eliminated_buses == [2]
    (agg,) = result.aggregated_lines
    assert agg.absorbed not in ([1], [2])  # a synthetic series line
    assert (agg.bus_a_uid, agg.bus_b_uid) == (1, 3)
    (line,) = result.case.array("line_array")
    assert line["tmax_ab"] == "tmax_ab_red"
    assert line["tmax_ba"] == "tmax_ba_red"
    # b1→b3 = min(l1 a→b, l2 b→a); b3→b1 = min(l1 b→a, l2 a→b)
    assert _col(tmp_path, "tmax_ab", agg.uid) == [60, 90, 60, 60]
    assert _col(tmp_path, "tmax_ba", agg.uid) == [10, 20, 30, 40]


def test_series_merged_active_is_and_of_members(tmp_path: Path) -> None:
    """l2 out in stage 2: the chain is open, so the corridor is inactive
    and carries no capacity there."""
    _write_stage(tmp_path / "Line" / "active.parquet", {2: [1, 0]}, "int32")
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [100] * 4, 2: [50] * 4})
    _write_sb(tmp_path / "Line" / "tmax_ba.parquet", {1: [100] * 4, 2: [50] * 4})
    case = _series_case()
    for ln in case.array("line_array"):
        ln["active"] = "active" if ln["uid"] == 2 else 1
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    df = _read_wide(tmp_path / "Line" / "active_red.parquet")
    assert df[f"uid:{agg.uid}"].tolist() == [1, 0]
    assert _col(tmp_path, "tmax_ab", agg.uid) == [50, 50, 0, 0]


def test_series_merged_reactance_schedule_is_sum(tmp_path: Path) -> None:
    """X/V² of a chain is the sum of the members' X/V² (V = 1 here, so the
    equivalent, written with V = 10, has X_eq / 100 = Σ X)."""
    _write_stage(
        tmp_path / "Line" / "reactance.parquet",
        {1: [0.1, 0.2], 2: [0.3, 0.3]},
        "float64",
    )
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [100] * 4, 2: [50] * 4})
    _write_sb(tmp_path / "Line" / "tmax_ba.parquet", {1: [100] * 4, 2: [50] * 4})
    case = _series_case()
    for ln in case.array("line_array"):
        ln["reactance"] = "reactance"
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    df = _read_wide(tmp_path / "Line" / "reactance_red.parquet")
    x = [v / 100.0 for v in df[f"uid:{agg.uid}"].tolist()]
    assert x == [pytest.approx(0.4), pytest.approx(0.5)]


# ── parallel merge ─────────────────────────────────────────────────────────


def _parallel_case() -> Case:
    """b1 (gen) ═ l1, l2 ═ b2 (load); l2 written b2→b1."""
    return _case([1, 2], [_ln(1, 1, 2), _ln(2, 2, 1)], gen=1, load=2)


def test_parallel_merged_tmax_is_susceptance_share(tmp_path: Path) -> None:
    """Equal reactances: each member carries half the group flow, so the
    group capacity is 2 · min(member capacities) while both are active,
    and the remaining member's own capacity when l1 is out."""
    _write_stage(tmp_path / "Line" / "active.parquet", {1: [1, 0]}, "int32")
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [100] * 4, 2: [7] * 4})
    _write_sb(tmp_path / "Line" / "tmax_ba.parquet", {1: [90] * 4, 2: [30] * 4})
    case = _parallel_case()
    case.array("line_array")[0]["active"] = "active"
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    assert agg.absorbed not in ([1], [2], [1, 2])  # one synthetic member
    # b1→b2: l1 a→b (100) with l2 b→a (30); l1 out in stage 2
    assert _col(tmp_path, "tmax_ab", agg.uid) == [60, 60, 30, 30]
    assert _col(tmp_path, "tmax_ba", agg.uid) == [14, 14, 7, 7]
    df = _read_wide(tmp_path / "Line" / "active_red.parquet")
    assert df[f"uid:{agg.uid}"].tolist() == [1, 1]


# ── nested: a parallel pair in series with a third line ────────────────────


def test_series_of_parallel_pair(tmp_path: Path) -> None:
    """b1 (gen) ═ l1, l2 ═ b2 (bare) ── l3 ── b3 (load), equal X:
    b1→b3 = min(2 · min(l1, l2), l3)."""
    case = _case([1, 2, 3], [_ln(1, 1, 2), _ln(2, 1, 2), _ln(3, 2, 3)], gen=1, load=3)
    _write_sb(
        tmp_path / "Line" / "tmax_ab.parquet",
        {1: [10, 20, 30, 40], 2: [5, 15, 30, 30], 3: [12, 12, 50, 50]},
    )
    _write_sb(
        tmp_path / "Line" / "tmax_ba.parquet", {1: [1] * 4, 2: [1] * 4, 3: [9] * 4}
    )
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    assert _col(tmp_path, "tmax_ab", agg.uid) == [10, 12, 50, 50]
    assert _col(tmp_path, "tmax_ba", agg.uid) == [2, 2, 2, 2]


def test_parallel_merged_tmax_follows_reactance_schedule(tmp_path: Path) -> None:
    """X1 = 0.1, X2 = 0.2 → shares 2/3, 1/3: the group limit is
    min(tmax1 · 3/2, tmax2 · 3); in stage 2 X2 = 0.1 (equal shares)."""
    _write_stage(
        tmp_path / "Line" / "reactance.parquet",
        {1: [0.1, 0.1], 2: [0.2, 0.1]},
        "float64",
    )
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [100] * 4, 2: [100] * 4})
    _write_sb(tmp_path / "Line" / "tmax_ba.parquet", {1: [100] * 4, 2: [10] * 4})
    case = _case([1, 2], [_ln(1, 1, 2), _ln(2, 1, 2)], gen=1, load=2)
    for ln in case.array("line_array"):
        ln["reactance"] = "reactance"
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    assert _col(tmp_path, "tmax_ab", agg.uid) == [
        pytest.approx(150.0),
        pytest.approx(150.0),
        pytest.approx(200.0),
        pytest.approx(200.0),
    ]
    assert _col(tmp_path, "tmax_ba", agg.uid) == [
        pytest.approx(30.0),
        pytest.approx(30.0),
        pytest.approx(20.0),
        pytest.approx(20.0),
    ]


def test_parallel_merged_tmax_unlimited_member(tmp_path: Path) -> None:
    """An unlimited member never binds: the limited one alone sets the
    group capacity through its share (equal X → 2 · 40)."""
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [40] * 4, 2: [np.inf] * 4})
    _write_sb(tmp_path / "Line" / "tmax_ba.parquet", {1: [40] * 4, 2: [np.inf] * 4})
    case = _case([1, 2], [_ln(1, 1, 2), _ln(2, 1, 2)], gen=1, load=2)
    result = _reduce(case, tmp_path, target=2)
    (agg,) = result.aggregated_lines
    assert _col(tmp_path, "tmax_ab", agg.uid) == [80, 80, 80, 80]


# ── merge trees from simplify_local ────────────────────────────────────────


def test_simplify_local_records_merge_trees() -> None:
    case = _case([1, 2, 3], [_ln(1, 1, 2), _ln(2, 1, 2), _ln(3, 3, 2)], gen=1, load=3)
    for ln in case.array("line_array"):
        ln["tmax_ab"] = ln["tmax_ba"] = 100.0
    sr = simplify_local(build_line_graph(case), injection_bus_uids={1, 3})
    (tree,) = sr.surviving_trees
    assert tree.kind == "series"
    assert sorted(tree.leaf_uids()) == [1, 2, 3]
    assert sr.surviving_absorbed == [tree.leaf_uids()]
    kinds = {child.kind: fwd for child, fwd in tree.children}
    # chain order from tree.a_uid; l3 is written b3→b2, the pair b1→b2
    if tree.a_uid == 1:
        assert [c.kind for c, _ in tree.children] == ["parallel", "line"]
        assert kinds == {"parallel": True, "line": False}
    else:
        assert tree.a_uid == 3
        assert [c.kind for c, _ in tree.children] == ["line", "parallel"]
        assert kinds == {"line": True, "parallel": False}


# ── missing data is an error, never a silent 0 ─────────────────────────────


def _eq(uid: int, absorbed: list[int]) -> AggregatedLine:
    return AggregatedLine(
        uid=uid,
        name=f"agg_{uid}",
        bus_a_uid=1,
        bus_b_uid=2,
        reactance=0.05,
        resistance=0.0,
        tmax_ab=100.0,
        tmax_ba=100.0,
        absorbed=absorbed,
    )


def test_unknown_member_uid_is_an_error(tmp_path: Path) -> None:
    """A synthetic uid with no merge tree must not fall back to 0."""
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [10] * 4})
    with pytest.raises(ValueError, match="uid 1000003"):
        aggregate_line_schedules(
            case_dir=tmp_path,
            input_directory=".",
            reduced_tag="t",
            aggregated_lines=[_eq(9, [1000003])],
            original_line_array=[{"uid": 1, "tmax_ab": "tmax_ab"}],
        )


def test_stem_without_column_is_an_error(tmp_path: Path) -> None:
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [10] * 4})
    with pytest.raises(ValueError, match="uid:2"):
        aggregate_line_schedules(
            case_dir=tmp_path,
            input_directory=".",
            reduced_tag="t",
            aggregated_lines=[_eq(9, [1, 2])],
            original_line_array=[
                {"uid": 1, "tmax_ab": "tmax_ab"},
                {"uid": 2, "tmax_ab": "tmax_ab"},
            ],
        )


def test_foreign_stem_is_an_error(tmp_path: Path) -> None:
    """A stem other than the field name names a file the reducer does not
    aggregate: refusing beats writing the JSON scalar fallback."""
    _write_sb(tmp_path / "Line" / "tmax_ab.parquet", {1: [10] * 4})
    with pytest.raises(ValueError, match="tmax_derated"):
        aggregate_line_schedules(
            case_dir=tmp_path,
            input_directory=".",
            reduced_tag="t",
            aggregated_lines=[_eq(9, [1, 2])],
            original_line_array=[
                {"uid": 1, "tmax_ab": "tmax_ab"},
                {"uid": 2, "tmax_ab": "tmax_derated"},
            ],
        )


def test_merge_node_leaf_uids() -> None:
    leaf = MergeNode(kind="line", uid=4, a_uid=1, b_uid=2)
    par = MergeNode(kind="parallel", uid=9, a_uid=1, b_uid=2, children=((leaf, True),))
    assert par.leaf_uids() == [4]


# ── malformed schedules are errors too ─────────────────────────────────────


def _agg(tmp_path: Path, lines: list[dict[str, Any]]) -> dict[str, str]:
    return aggregate_line_schedules(
        case_dir=tmp_path,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(9, [int(ln["uid"]) for ln in lines])],
        original_line_array=lines,
        corridor_capacity="sum",  # schedule reading, not the capacity rule
    )


def test_schedule_missing_a_stage_is_an_error(tmp_path: Path) -> None:
    """reactance covers stage 1 only, active stages 1-2: no silent fill."""
    _write_stage(tmp_path / "Line" / "active.parquet", {1: [1, 1]}, "int32")
    pd.DataFrame({"stage": [1], "uid:1": [0.1]}).to_parquet(
        tmp_path / "Line" / "reactance.parquet", index=False
    )
    with pytest.raises(ValueError, match="no row 2 for uid:1"):
        _agg(tmp_path, [{"uid": 1}])


def test_long_schedule_with_a_hole_is_an_error(tmp_path: Path) -> None:
    """Long format: uid 2 has no stage-2 row -> NaN after the pivot."""
    (tmp_path / "Line").mkdir()
    pd.DataFrame(
        {"stage": [1, 2, 1], "uid": [1, 1, 2], "value": [0.1, 0.1, 0.2]}
    ).to_parquet(tmp_path / "Line" / "reactance.parquet", index=False)
    with pytest.raises(ValueError, match="uid:2 has missing values"):
        _agg(tmp_path, [{"uid": 1}, {"uid": 2}])


def test_repeated_rows_are_an_error(tmp_path: Path) -> None:
    (tmp_path / "Line").mkdir()
    pd.DataFrame({"stage": [1, 1], "uid:1": [0.1, 0.2]}).to_parquet(
        tmp_path / "Line" / "reactance.parquet", index=False
    )
    with pytest.raises(ValueError, match="repeats a stage/block row"):
        _agg(tmp_path, [{"uid": 1}])


def test_schedule_without_stage_column_is_an_error(tmp_path: Path) -> None:
    (tmp_path / "Line").mkdir()
    pd.DataFrame({"uid:1": [0.1]}).to_parquet(
        tmp_path / "Line" / "reactance.parquet", index=False
    )
    with pytest.raises(ValueError, match="no stage column"):
        _agg(tmp_path, [{"uid": 1}])
    pd.DataFrame({"uid:1": [10.0]}).to_parquet(
        tmp_path / "Line" / "tmax_ab.parquet", index=False
    )
    with pytest.raises(ValueError, match="no stage column"):
        _agg(tmp_path, [{"uid": 1}])


def test_stage_only_tmax_schedule(tmp_path: Path) -> None:
    """A tmax schedule without a block column is per stage."""
    _write_stage(
        tmp_path / "Line" / "tmax_ab.parquet", {1: [5, 6], 2: [1, 2]}, "float64"
    )
    out = _agg(tmp_path, [{"uid": 1, "tmax_ba": 3}, {"uid": 2, "tmax_ba": 4}])
    assert out == {"tmax_ab": "tmax_ab_t", "tmax_ba": "tmax_ba_t"}
    raw = pd.read_parquet(tmp_path / "Line" / "tmax_ab_t.parquet")
    assert list(raw.columns) == ["stage", "uid", "value"]
    df = _read_wide(tmp_path / "Line" / "tmax_ab_t.parquet")
    assert df["uid:9"].tolist() == [6.0, 8.0]
    assert _read_wide(tmp_path / "Line" / "tmax_ba_t.parquet")["uid:9"].tolist() == [
        7.0,
        7.0,
    ]


# ── protected lines keep their own schedules ───────────────────────────────


def test_protected_lines_keep_their_original_schedule_refs(tmp_path: Path) -> None:
    """A protected line is re-emitted with its original uid: its field must
    keep pointing at the ORIGINAL schedule (which has its uid column), and
    a scalar must stay a scalar -- not be rewritten to the equivalents'
    ``<field>_<tag>`` stem, which has no column for it."""
    case = _case(
        [1, 2, 3],
        [
            _ln(1, 1, 2),
            _ln(2, 2, 3),
            _ln(3, 1, 3),  # protected, scheduled
            _ln(4, 1, 3, tmax_ab=70.0, tmax_ba=70.0),  # protected, scalar
        ],
        gen=1,
        load=3,
    )
    _write_sb(
        tmp_path / "Line" / "tmax_ab.parquet",
        {1: [100] * 4, 2: [50] * 4, 3: [9] * 4},
    )
    _write_sb(
        tmp_path / "Line" / "tmax_ba.parquet",
        {1: [100] * 4, 2: [50] * 4, 3: [8] * 4},
    )
    result = reduce_case(
        case,
        ReduceConfig(
            target_buses=2,
            parquet_case_dir=str(tmp_path),
            reduced_tag="red",
            protected_line_uids=(3, 4),
        ),
    )
    by_uid = {int(ln["uid"]): ln for ln in result.case.array("line_array")}
    assert by_uid[3]["tmax_ab"] == "tmax_ab"
    assert by_uid[3]["tmax_ba"] == "tmax_ba"
    assert by_uid[4]["tmax_ab"] == pytest.approx(70.0)
    (agg,) = result.aggregated_lines
    assert by_uid[agg.uid]["tmax_ab"] == "tmax_ab_red"
    assert _col(tmp_path, "tmax_ab", agg.uid) == [50] * 4
