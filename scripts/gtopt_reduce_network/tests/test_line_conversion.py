# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every original line as a function of its reduced line."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream
from gtopt_shared import output_reader as orr

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._line_conversion import (
    DROPPED_CORRIDOR,
    INTRA_CLUSTER,
    KEPT,
    MEMBER,
    NOT_MODELLED,
    LineConversionRow,
    build_line_conversion,
    load_line_conversion,
    save_line_conversion,
)
from gtopt_reduce_network._local_simplify import MergeNode
from gtopt_reduce_network._project_dispatch import project_results
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network._topology import build_line_graph


def _line(uid: int, a: int, b: int, x: float | None, **extra: Any) -> dict[str, Any]:
    out: dict[str, Any] = {"uid": uid, "name": f"l{uid}", "bus_a": a, "bus_b": b}
    if x is not None:
        out["reactance"] = x
    return out | {"voltage": 10.0, "tmax_ab": 100.0, "tmax_ba": 100.0} | extra


def _case(lines: list[dict[str, Any]], n_buses: int) -> Case:
    raw = {
        "options": {},
        "simulation": {},
        "system": {
            "bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, n_buses + 1)],
            "line_array": lines,
        },
    }
    case = Case(raw=raw)
    _index_buses(case)
    return case


def _by_uid(rows: list[LineConversionRow]) -> dict[int, LineConversionRow]:
    return {r.original_line_uid: r for r in rows}


def _groups(*groups: tuple[int, ...]) -> dict[int, str]:
    return {b: f"g{i}" for i, g in enumerate(groups) for b in g}


def _reduce(case: Case, groups: dict[int, str], **cfg: Any) -> Any:
    return reduce_case(
        case,
        ReduceConfig(target_buses=len(set(groups.values())), bus_groups=groups, **cfg),
    )


def test_parallel_lines_share_by_susceptance_and_sign() -> None:
    """x = 0.1 and 0.3 carry 3/4 and 1/4; line 2 is written from 2 to 1."""
    lines = [
        _line(1, 1, 2, 0.1, resistance=0.01),
        _line(2, 2, 1, 0.3, resistance=0.03),
    ]
    rows = _by_uid(_reduce(_case(lines, 2), _groups((1,), (2,))).line_conversion)
    assert rows[1].factor == pytest.approx(0.75)
    assert rows[2].factor == pytest.approx(-0.25)
    assert {r.rule for r in rows.values()} == {MEMBER}
    assert rows[1].reduced_line_uid == rows[2].reduced_line_uid
    # r * f^2: 0.01 * 9/16 and 0.03 * 1/16
    assert rows[1].loss_share == pytest.approx(0.75)
    assert rows[2].loss_share == pytest.approx(0.25)


def test_tap_ratio_changes_the_share() -> None:
    lines = [_line(1, 1, 2, 0.1), _line(2, 1, 2, 0.1, tap_ratio=1.25)]
    case = _case(lines, 2)
    graph = build_line_graph(case)
    corridor = AggregatedLine(
        uid=9, name="c", bus_a_uid=1, bus_b_uid=2, reactance=0.05, resistance=0.0,
        tmax_ab=1.0, tmax_ba=1.0, absorbed=[1, 2], absorbed_forward=[True, True],
    )  # fmt: skip
    rows = _by_uid(build_line_conversion([1, 2], graph, [corridor], {}, [9]))
    assert rows[1].factor == pytest.approx(1.25 / 2.25)
    assert rows[2].factor == pytest.approx(1.0 / 2.25)


def test_series_and_parallel_merges_reach_the_original_lines() -> None:
    """1-3-2 (0.1 + 0.1) in parallel with 1-2 (0.2): half each; the piece
    2->3 is written backwards."""
    lines = [_line(1, 1, 3, 0.1), _line(2, 2, 3, 0.1), _line(3, 1, 2, 0.2)]
    graph = build_line_graph(_case(lines, 3))
    leaf = [MergeNode("line", u, a, b) for u, a, b in ((1, 1, 3), (2, 2, 3), (3, 1, 2))]
    chain = MergeNode("series", 50, 1, 2, ((leaf[0], True), (leaf[1], False)))
    tree = MergeNode("parallel", 51, 1, 2, ((chain, True), (leaf[2], True)))
    corridor = AggregatedLine(
        uid=9, name="c", bus_a_uid=2, bus_b_uid=1, reactance=0.1, resistance=0.0,
        tmax_ab=1.0, tmax_ba=1.0, absorbed=[51], absorbed_forward=[False],
    )  # fmt: skip
    rows = _by_uid(build_line_conversion([1, 2, 3], graph, [corridor], {51: tree}, [9]))
    assert [rows[u].factor for u in (1, 2, 3)] == pytest.approx([-0.5, 0.5, -0.5])
    # no resistance anywhere: shared by the squared factor
    assert sum(r.loss_share or 0.0 for r in rows.values()) == pytest.approx(1.0)


def test_hvdc_members_share_by_capacity() -> None:
    def factors(caps: list[dict[str, Any]]) -> list[float | None]:
        lines = [_line(i + 1, 1, 2, None, type="dc", **c) for i, c in enumerate(caps)]
        rows = _reduce(_case(lines, 2), _groups((1,), (2,))).line_conversion
        return [r.factor for r in rows]

    big = {"tmax_ab": 300.0, "tmax_ba": 300.0}
    none = {"tmax_ab": 0.0, "tmax_ba": 0.0}
    free = {"tmax_ab": None, "tmax_ba": None}
    assert factors([big, {}]) == pytest.approx([0.75, 0.25])
    assert factors([none, none]) == pytest.approx([0.5, 0.5])
    assert factors([free, {}]) == pytest.approx([1.0, 0.0])


def test_rules_of_the_lines_without_a_member_row() -> None:
    lines = [
        _line(1, 1, 2, 0.1),  # inside group 0
        _line(2, 2, 3, 0.1),  # corridor
        _line(3, 3, 4, 0.1, tmax_ab=1.0, tmax_ba=1.0),  # small: left out
        _line(4, 2, 3, 0.1, active=False),
        _line(5, 1, 4, 0.1),
    ]
    result = _reduce(
        _case(lines, 4),
        _groups((1, 2), (3,), (4,)),
        drop_lines_below_mw=10.0,
        protected_line_uids=(5,),
    )
    rows = _by_uid(result.line_conversion)
    assert rows[1].rule == INTRA_CLUSTER and rows[1].factor is None
    assert rows[2].rule == MEMBER and rows[2].factor == pytest.approx(1.0)
    assert rows[3].rule == DROPPED_CORRIDOR and rows[3].factor == 0.0
    assert rows[4].rule == NOT_MODELLED and rows[4].factor is None
    assert rows[5] == LineConversionRow(5, 5, 1.0, 1.0, KEPT)


def test_conversion_reproduces_the_dc_flows() -> None:
    """Reduce only parallel lines (no approximation): the converted flows
    are the DC flows of the full network."""
    lines = [
        _line(1, 1, 2, 0.1),
        _line(2, 2, 1, 0.2),
        _line(3, 2, 3, 0.15),
        _line(4, 3, 1, 0.3),
        _line(5, 1, 3, 0.1),
    ]
    case = _case(lines, 3)
    result = _reduce(case, _groups((1,), (2,), (3,)))
    inj = {1: 90.0, 2: -30.0, 3: -60.0}

    def flows(c: Case) -> dict[int, float]:
        # nodal DC power flow, bus 3 as reference
        g = build_line_graph(c)
        n = g.n_buses
        lap = np.zeros((n, n))
        for a, b, x in zip(g.line_a, g.line_b, g.line_x):
            lap[a, a] += 1 / x
            lap[b, b] += 1 / x
            lap[a, b] -= 1 / x
            lap[b, a] -= 1 / x
        p = np.array([inj[u] for u in g.bus_uids])
        theta = np.zeros(n)
        theta[:-1] = np.linalg.solve(lap[:-1, :-1], p[:-1])
        return {
            u: float((theta[a] - theta[b]) / x)
            for u, a, b, x in zip(g.line_uids, g.line_a, g.line_b, g.line_x)
        }

    full, reduced = flows(case), flows(result.case)
    for row in result.line_conversion:
        assert row.reduced_line_uid is not None and row.factor is not None
        assert row.factor * reduced[row.reduced_line_uid] == pytest.approx(
            full[row.original_line_uid]
        )


def test_save_and_load(tmp_path: Path) -> None:
    rows = [
        LineConversionRow(1, 9, -0.25, 0.5, MEMBER),
        LineConversionRow(2, None, None, None, INTRA_CLUSTER),
    ]
    save_line_conversion(rows, tmp_path / "c.csv")
    assert load_line_conversion(tmp_path / "c.csv") == rows


# ---------------------------------------------------------------------------
# project_results
# ---------------------------------------------------------------------------

_ROWS = [
    LineConversionRow(1, 100, 0.75, 0.9, MEMBER),
    LineConversionRow(2, 100, -0.25, 0.1, MEMBER),
    LineConversionRow(3, None, 0.0, 0.0, DROPPED_CORRIDOR),
    LineConversionRow(4, None, None, None, INTRA_CLUSTER),
    LineConversionRow(5, 5, 1.0, 1.0, KEPT),
    LineConversionRow(6, None, None, None, NOT_MODELLED),
]


def _project(src: Path, rows: list[LineConversionRow] | None = None) -> Path:
    dst = src.parent / "projected"
    project_results(
        src,
        busmap=[],
        line_conversion=_ROWS if rows is None else rows,
        aggregator=[],
        output_dir=dst,
    )
    return dst


def _write(src: Path, stem: str, rows: list[tuple[int, float]]) -> None:
    path = src / "Line" / f"{stem}.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    pd.DataFrame(
        {
            "stage": 1,
            "block": [1 + i // 2 for i in range(len(rows))],
            "uid": [u for u, _ in rows],
            "value": [v for _, v in rows],
        }
    ).to_parquet(path)


def _read(dst: Path, stem: str) -> dict[tuple[int, int], float]:
    df = pd.read_parquet(dst / "Line" / f"{stem}.parquet")
    return {(int(b), int(u)): v for b, u, v in zip(df["block"], df["uid"], df["value"])}


def test_projection_of_flows_losses_and_duals(tmp_path: Path) -> None:
    src = tmp_path / "reduced"
    _write(src, "flow_sol", [(100, 40.0), (5, 7.0), (100, -8.0), (5, 0.0)])
    _write(src, "flowp_sol", [(100, 40.0), (5, 7.0), (100, 0.0), (5, 0.0)])
    _write(src, "flown_sol", [(100, 0.0), (5, 0.0), (100, 8.0), (5, 0.0)])
    _write(src, "loss_sol", [(100, 2.0), (5, 0.5), (100, 0.0), (5, 0.0)])
    _write(src, "flow_cost", [(100, -3.0), (5, -1.0), (100, 0.0), (5, 0.0)])
    dst = _project(src)
    flow = _read(dst, "flow_sol")
    # lines 4 (inside one bus) and 6 (out of service) have no row
    assert {u for _, u in flow} == {1, 2, 3, 5}
    assert [flow[1, u] for u in (1, 2, 3, 5)] == [30.0, -10.0, 0.0, 7.0]
    assert [flow[2, u] for u in (1, 2, 3, 5)] == [-6.0, 2.0, 0.0, 0.0]
    pos, neg = _read(dst, "flowp_sol"), _read(dst, "flown_sol")
    assert min(*pos.values(), *neg.values()) == 0.0
    assert {k: pos[k] - neg[k] for k in flow} == flow
    loss = _read(dst, "loss_sol")
    assert [loss[1, u] for u in (1, 2, 3, 5)] == pytest.approx([1.8, 0.2, 0.0, 0.5])
    # a reduced cost belongs to the reduced line: only the kept line has it
    assert _read(dst, "flow_cost") == {(1, 5): -1.0, (2, 5): 0.0}


def test_projection_errors(tmp_path: Path) -> None:
    src = tmp_path / "a" / "reduced"
    _write(src, "flowp_sol", [(100, 1.0)])
    with pytest.raises(ValueError, match="flown_sol is needed"):
        _project(src)
    src = tmp_path / "b" / "reduced"
    _write(src, "flow_sol", [(777, 1.0)])
    with pytest.raises(ValueError, match="not in the line"):
        _project(src)
    src = tmp_path / "c" / "reduced"
    (src / "Line").mkdir(parents=True)
    pd.DataFrame({"flow": [1.0]}).to_parquet(src / "Line" / "flow_sol.parquet")
    with pytest.raises(ValueError, match="columns uid and value"):
        _project(src)


@pytest.mark.parametrize("layout", LAYOUTS)
def test_projection_over_hive_layouts(tmp_path: Path, layout: str) -> None:
    src = tmp_path / "reduced"
    for stem, sign in (("flowp_sol", 1.0), ("flown_sol", 0.0)):
        cells = {
            (scene, phase): long_table([(1, phase, 1, 100, sign * 10.0 * scene)])
            for scene in (1, 2)
            for phase in (1, 2)
        }
        write_stream(src, f"Line/{stem}", cells, layout=layout)
    dst = _project(src)
    neg = orr.read_stream(dst, "Line/flown_sol")
    assert neg is not None
    df = neg.to_pandas()
    assert sorted(df.loc[df["uid"] == 2, "value"]) == [2.5, 2.5, 5.0, 5.0]
    assert set(df.loc[df["uid"] != 2, "value"]) == {0.0}
