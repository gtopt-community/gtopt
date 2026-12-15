# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--flowgates iterate`` (``flowgate_iterate``)."""

from __future__ import annotations

import argparse
import shutil
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from ose2gtopt.builder import CaseBuild
from ose2gtopt.flowgate_iterate import iterate_flowgates, read_solution
from ose2gtopt.intra_limits import FlowgateContext
from ose2gtopt.main import _iterate_if_asked
from ose2gtopt.reduction import EquivalentOptions, finish_reduction
from ose2gtopt.tests.test_intra_limits import (
    COUPLER_BA,
    COUPLER_X,
    _corridor,
    _coupler_build,
    _group,
)

#: G -> A flow on the reduced corridor that loads the coupler over its
#: 100 MW limit (2/3 of it goes through the coupler), and one that does not
OVER, UNDER = 300.0, 140.0
SHARE = 20.0 / (20.0 + 10.0 + COUPLER_X)


def _reduced(seed: str | None = None) -> tuple[CaseBuild, FlowgateContext, int]:
    build = _coupler_build(extra_path=True)
    opts = EquivalentOptions(equivalent="kron", flowgates="iterate", flowgate_seed=seed)
    _net, extra = finish_reduction(build, _group(), opts)
    ctx = extra.pop("flowgate_context")
    line = _corridor(build, "G 220", "A 220")
    sign = 1 if line["bus_a"] == "G 220" else -1
    return build, ctx, sign * int(line["uid"])


def _write_flows(results: Path, uid: int, flow: float) -> None:
    (results / "Line").mkdir(parents=True, exist_ok=True)
    cells = sorted(COUPLER_BA)
    sign = 1.0 if uid > 0 else -1.0
    pq.write_table(
        pa.table(
            {
                "scenario": [1] * len(cells),
                "stage": [s for s, _b in cells],
                "block": [b for _s, b in cells],
                "uid": [abs(uid)] * len(cells),
                "value": [sign * flow] * len(cells),
            }
        ),
        results / "Line" / "flow_sol.parquet",
    )


def _fake_solver(tmp_path: Path, uid: int, flows: list[float], rc: int = 0) -> Any:
    def solve(k: int) -> tuple[int, Path]:
        results = tmp_path / f"r{k}"
        _write_flows(results, uid, flows[min(k, len(flows) - 1)])
        return rc, results

    return solve


def test_iterate_adds_the_violated_line(tmp_path: Path) -> None:
    build, ctx, uid = _reduced()
    assert ctx.gated == set() and ctx.candidates() == [2]
    assert "user_constraint_array" not in build.planning["system"]
    writes: list[int] = []
    rounds: list[int] = []
    report = iterate_flowgates(
        build,
        ctx,
        write=lambda: writes.append(1),
        solve=_fake_solver(tmp_path, uid, [OVER, UNDER]),
        log=lambda rnd: rounds.append(rnd.round),
    )
    assert report.converged and rounds == [0, 1] and len(writes) == 2
    first, second = report.rounds
    assert first.gated == 0 and first.checked == 1
    (viol,) = first.violations
    assert viol.line == "Aux 220->A 220 2" and viol.blocks == len(COUPLER_BA)
    assert viol.excess_max == pytest.approx(SHARE * OVER - 100.0, abs=1e-3)
    assert first.added == ["Aux 220->A 220 2"]
    assert second.gated == 1 and second.checked == 0 and not second.violations
    assert second.gated_excess_max <= 0.0
    assert report.lines == ["Aux 220->A 220 2"]
    names = [u["name"] for u in build.planning["system"]["user_constraint_array"]]
    assert names == ["flowgate Aux 220->A 220 2 ab", "flowgate Aux 220->A 220 2 ba"]


def test_iterate_stops(tmp_path: Path) -> None:
    # max rounds reached: the violation is reported, nothing is added
    build, ctx, uid = _reduced()
    report = iterate_flowgates(
        build,
        ctx,
        write=lambda: None,
        solve=_fake_solver(tmp_path, uid, [OVER]),
        max_rounds=1,
    )
    assert not report.converged and report.rounds[0].violations
    assert not report.rounds[0].added and not report.lines
    # within the tolerance: converged at once
    build, ctx, uid = _reduced()
    report = iterate_flowgates(
        build,
        ctx,
        write=lambda: None,
        solve=_fake_solver(tmp_path, uid, [101.0 / SHARE]),
        tolerance=0.05,
    )
    assert report.converged and len(report.rounds) == 1
    # a failed solve stops the iteration
    build, ctx, uid = _reduced()
    report = iterate_flowgates(
        build, ctx, write=lambda: None, solve=_fake_solver(tmp_path, uid, [OVER], rc=3)
    )
    assert not report.converged and report.rounds[0].rc == 3
    assert not report.rounds[0].violations
    with pytest.raises(ValueError, match="max_rounds"):
        iterate_flowgates(build, ctx, write=lambda: None, solve=print, max_rounds=0)
    with pytest.raises(ValueError, match="tolerance"):
        iterate_flowgates(build, ctx, write=lambda: None, solve=print, tolerance=-1)


def test_iterate_seed_and_options(tmp_path: Path) -> None:
    csv_path = tmp_path / "seed.csv"
    csv_path.write_text("uid\n2\n", encoding="utf-8")
    build, ctx, _uid = _reduced(str(csv_path))
    assert ctx.gated == {2} and ctx.candidates() == []
    assert len(build.planning["system"]["user_constraint_array"]) == 2
    with pytest.raises(ValueError, match="seed"):
        EquivalentOptions(flowgates="auto", flowgate_seed="auto")


def test_read_solution(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError, match="no line flows"):
        read_solution(tmp_path)
    _write_flows(tmp_path, 7, 5.0)
    cells = {(1, s, b): 5.0 for s, b in sorted(COUPLER_BA)}
    assert read_solution(tmp_path) == {"line(7).flow": cells}
    # gtopt may write a directory of partitions
    part = tmp_path / "part"
    _write_flows(part, 7, 5.0)
    table = pq.read_table(part / "Line" / "flow_sol.parquet").append_column(
        "scene", pa.array([1] * len(cells))
    )
    (part / "Line" / "flow_sol.parquet").unlink()
    for cls, stem in (("Line", "flow_sol"), ("Generator", "generation_sol")):
        pq.write_to_dataset(
            table, part / cls / f"{stem}.parquet", partition_cols=["scene"]
        )
    sol = read_solution(part)
    assert sol["line(7).flow"] == cells and sol["generator(7).generation"] == cells


def test_cli_iterate(tmp_path: Path) -> None:
    true = shutil.which("true")
    assert true is not None
    build, ctx, _uid = _reduced()
    extra: dict[str, Any] = {"flowgate_context": ctx}
    args = argparse.Namespace(
        output=tmp_path,
        gtopt=true,
        flowgate_solver="highs",
        flowgate_max_rounds=3,
        flowgate_tolerance=0.01,
    )
    # `true` leaves no results: an error, never "no violation"
    with pytest.raises(FileNotFoundError, match="no line flows"):
        _iterate_if_asked(build, extra, args, "case")
    assert (tmp_path / "case.json").is_file()
    assert (tmp_path / "flowgate_round0.log").is_file()
    plain: dict[str, Any] = {}
    _iterate_if_asked(build, plain, args, "case")
    assert not plain
