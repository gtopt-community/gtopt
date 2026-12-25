# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Corridors whose lines are expanded: the equivalent follows them in time.

A circuit commissioned at a later stage (or re-conductored: new reactance
and rating) changes the parallel X / R and the share capacity of its
corridor from that stage on, whichever field carries the change and
whether it is a parquet schedule or an inline list.
"""

from __future__ import annotations

import json
import logging
import os
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_reduce_network._io import load_case
from gtopt_reduce_network._reduce import ReduceConfig, ReduceResult, reduce_case
from gtopt_reduce_network._topology import build_line_graph, flat_numbers

_BLOCKS = [1, 2, 3, 4]  # two stages of two blocks


def _line(uid: int, a: str, b: str, **kw: Any) -> dict[str, Any]:
    line = {"uid": uid, "name": f"l{uid}", "bus_a": a, "bus_b": b, "voltage": 10.0}
    return line | {"reactance": 0.1, "tmax_ab": 100.0, "tmax_ba": 100.0} | kw


def _case(tmp: Path, second: dict[str, Any], tables: dict[str, list[float]]) -> Path:
    """Triangle b1 (cheap) - b2 (load, dear) - b3, corridor b1-b2 of two
    circuits; ``second`` holds the fields of circuit 2 and ``tables`` its
    parquet schedules."""
    (tmp / "in" / "Line").mkdir(parents=True)
    for name, vals in tables.items():
        cols: dict[str, Any] = {"stage": [1, 2]}
        if name.startswith("tmax"):
            cols = {"stage": [1, 1, 2, 2], "block": _BLOCKS}
        frame = pd.DataFrame(cols | {"uid": 2, "value": vals})
        frame.to_parquet(tmp / "in" / "Line" / f"{name}.parquet", index=False)
    stages = [
        {"uid": s + 1, "first_block": 2 * s, "count_block": 2, "active": 1}
        for s in range(2)
    ]
    raw = {
        "options": {
            "input_directory": "in",
            "output_format": "parquet",
            "model_options": {
                "use_kirchhoff": True,
                "use_single_bus": False,
                "demand_fail_cost": 1000,
                "scale_objective": 1,
            },
        },
        "simulation": {
            "block_array": [{"uid": b, "duration": 1} for b in _BLOCKS],
            "stage_array": stages,
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "expansion",
            "bus_array": [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 900},
                {"uid": 2, "name": "g2", "bus": "b2", "gcost": 90, "capacity": 900},
            ],
            "demand_array": [
                {"uid": 1, "name": "d2", "bus": "b2", "lmax": [[400, 400], [400, 400]]},
                {"uid": 2, "name": "d3", "bus": "b3", "lmax": [[20, 60], [20, 60]]},
            ],
            "line_array": [
                _line(1, "b1", "b2"),
                _line(2, "b1", "b2", **second),
                _line(3, "b1", "b3", reactance=0.2),
                _line(4, "b3", "b2", reactance=0.2),
            ],
        },
    }
    path = tmp / "case.json"
    path.write_text(json.dumps(raw), encoding="utf-8")
    return path


def _reduce(path: Path, tag: str = "red") -> ReduceResult:
    return reduce_case(
        load_case(path),
        ReduceConfig(
            target_buses=3,
            parquet_case_dir=str(path.parent),
            reduced_tag=tag,
            skip_local_simplify=True,
            bus_groups={1: "A", 2: "B", 3: "C"},
        ),
    )


def _corridor(path: Path, result: ReduceResult, field: str) -> list[float]:
    """``field`` of the b1-b2 equivalent, in file order."""
    uid = next(eq.uid for eq in result.aggregated_lines if 2 in eq.absorbed)
    line = next(ln for ln in result.case.array("line_array") if ln["uid"] == uid)
    assert line[field] == f"{field}_red"
    frame = pd.read_parquet(path.parent / "in" / "Line" / f"{field}_red.parquet")
    return frame[frame.uid == uid].sort_values("stage").value.tolist()


# (fields of circuit 2, its tables, X per stage, capacity per block)
_CASES = {
    "active-file": ({"active": "active"}, {"active": [0, 1]}, (0.1, 0.05), (100, 200)),
    "active-list": ({"active": [0, 1]}, {}, (0.1, 0.05), (100, 200)),
    "reactance-file": (
        {"reactance": "reactance"},
        {"reactance": [0.2, 0.1]},
        (0.2 / 3, 0.05),
        (150, 200),
    ),
    "reactance-list": ({"reactance": [0.2, 0.1]}, {}, (0.2 / 3, 0.05), (150, 200)),
    "reconductored": (
        {
            "reactance": [0.2, 0.1],
            "tmax_ab": "tmax_ab",
            "tmax_ba": [[40, 40], [90, 90]],
        },
        {"tmax_ab": [40.0, 40.0, 90.0, 90.0]},
        (0.2 / 3, 0.05),
        (120, 180),
    ),
}


@pytest.mark.parametrize("name", list(_CASES))
def test_equivalent_follows_the_expansion(tmp_path: Path, name: str) -> None:
    second, tables, x, cap = _CASES[name]
    path = _case(tmp_path, second, tables)
    result = _reduce(path)
    assert _corridor(path, result, "reactance") == pytest.approx(x)
    want = [cap[0], cap[0], cap[1], cap[1]]
    assert _corridor(path, result, "tmax_ab") == pytest.approx(want)
    assert _corridor(path, result, "tmax_ba") == pytest.approx(want)


@pytest.mark.parametrize("name", list(_CASES))
def test_gtopt_reduced_expansion_equals_full(tmp_path: Path, name: str) -> None:
    """Merging parallels is exact: same cost in both cases."""
    gtopt = os.environ.get("GTOPT_BIN", "")
    if not gtopt or not os.access(gtopt, os.X_OK):
        pytest.skip("no compiled gtopt (GTOPT_BIN)")
    second, tables, _, _ = _CASES[name]
    path = _case(tmp_path, second, tables)
    reduced = tmp_path / "reduced.json"
    reduced.write_text(json.dumps(_reduce(path).case.raw), encoding="utf-8")
    cost = []
    for case in (path, reduced):
        out = tmp_path / f"out_{case.stem}"
        args = [gtopt, "-s", str(case), "-d", str(out), "--solver", "highs"]
        proc = subprocess.run(
            args, cwd=tmp_path, check=False, capture_output=True, text=True
        )
        assert proc.returncode == 0, proc.stdout[-2000:] + proc.stderr[-2000:]
        cost.append(pd.read_csv(out / "solution.csv")["obj_value"].sum())
    assert cost[0] > 0
    assert cost[1] == pytest.approx(cost[0], rel=1e-9)


def test_constant_corridor_writes_no_impedance(tmp_path: Path) -> None:
    """``active`` that never changes a corridor moves only ``active``."""
    path = _case(tmp_path, {"active": "active"}, {"active": [1, 1]})
    result = _reduce(path)
    line_dir = tmp_path / "in" / "Line"
    assert (line_dir / "active_red.parquet").is_file()
    assert not (line_dir / "reactance_red.parquet").exists()
    assert not (line_dir / "tmax_ab_red.parquet").exists()
    assert result.case.array("line_array")


def test_without_tag_warns(tmp_path: Path, caplog: pytest.LogCaptureFixture) -> None:
    path = _case(tmp_path, {"active": [0, 1]}, {})
    with caplog.at_level(logging.WARNING):
        _reduce(path, tag="")
    assert "--reduced-tag" in caplog.text


@pytest.mark.parametrize(
    ("second", "match"),
    [
        ({"active": [0, 1, 1]}, "has 3 entries"),
        ({"reactance": [0.1, "x"]}, "non-numeric"),
    ],
)
def test_bad_inline_schedule_is_an_error(
    tmp_path: Path, second: dict[str, Any], match: str
) -> None:
    with pytest.raises(ValueError, match=match):
        _reduce(_case(tmp_path, second, {}))


@pytest.mark.parametrize("second", [{"active": [0, 1]}, {"tmax_ab": [[1, 1], [2, 2]]}])
def test_inline_schedule_needs_stages(tmp_path: Path, second: dict[str, Any]) -> None:
    path = _case(tmp_path, second, {})
    raw = json.loads(path.read_text(encoding="utf-8"))
    raw["simulation"] = {}
    path.write_text(json.dumps(raw), encoding="utf-8")
    with pytest.raises(ValueError, match="stage_array"):
        _reduce(path)


def test_inline_reactance_is_not_a_dc_line(tmp_path: Path) -> None:
    path = _case(tmp_path, {"reactance": [0.2, 0.1]}, {})
    graph = build_line_graph(load_case(path))
    assert not graph.dc_line_uids
    assert graph.line_x[1] == pytest.approx(0.15)


def test_flat_numbers() -> None:
    flat = flat_numbers([[1, 2.5], [True]])
    assert flat is not None and flat.tolist() == [1.0, 2.5, 1.0]
    assert flat_numbers([1, ["a"]]) is None
