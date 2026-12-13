# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Local simplify must be exact for DC-OPF.

Each test checks an equivalent analytically and, where it matters, by
solving the same small DC-OPF on the original and on the simplified
network (``scipy.optimize.linprog``, HiGHS): the optimal cost and the
flow through the merged corridor must agree.
"""

from __future__ import annotations

import copy
import json
import os
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest
from scipy.optimize import linprog

from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._local_simplify import SimplifyResult, simplify_local
from gtopt_reduce_network._reduce import (
    ReduceConfig,
    _is_frozen_line,
    is_lindistflow_case,
    reduce_case,
)
from gtopt_reduce_network._topology import LineGraph, build_line_graph
from gtopt_reduce_network.main import main


def _ln(
    uid: int, a: int | str, b: int | str, x: float, cap: float, **kw: Any
) -> dict[str, Any]:
    out: dict[str, Any] = {
        "uid": uid,
        "bus_a": a,
        "bus_b": b,
        "reactance": x,
        "tmax_ab": cap,
        "tmax_ba": cap,
    }
    out.update(kw)
    return out


def _graph(buses: list[int], lines: list[dict[str, Any]]) -> LineGraph:
    case = Case(
        raw={
            "options": {},
            "simulation": {},
            "system": {
                "bus_array": [{"uid": u, "name": f"b{u}"} for u in buses],
                "line_array": lines,
            },
        }
    )
    _index_buses(case)
    return build_line_graph(case)


# ── a tiny DC-OPF (θ, f, g) solved with linprog ────────────────────────────


@dataclass(frozen=True)
class _Net:
    buses: list[int]
    a: list[int]
    b: list[int]
    x: list[float]
    fab: list[float]
    fba: list[float]


def _net_of_graph(g: LineGraph) -> _Net:
    return _Net(
        buses=list(g.bus_uids),
        a=[g.bus_uids[int(i)] for i in g.line_a],
        b=[g.bus_uids[int(i)] for i in g.line_b],
        x=[float(v) for v in g.line_x],
        fab=[float(v) for v in g.line_fab],
        fba=[float(v) for v in g.line_fba],
    )


def _net_of_result(sr: SimplifyResult) -> _Net:
    return _Net(
        buses=list(sr.surviving_buses),
        a=list(sr.surviving_a),
        b=list(sr.surviving_b),
        x=list(sr.surviving_x),
        fab=list(sr.surviving_fab),
        fba=list(sr.surviving_fba),
    )


def _dcopf(
    net: _Net,
    gens: list[tuple[int, float, float]],
    loads: dict[int, float],
) -> tuple[float, np.ndarray]:
    """Min-cost DC-OPF.  ``gens`` = (bus, pmax, cost); returns (cost, f)."""
    nb, nl, ng = len(net.buses), len(net.x), len(gens)
    col = {u: i for i, u in enumerate(net.buses)}
    nv = nb + nl + ng
    a_eq: list[np.ndarray] = []
    b_eq: list[float] = []
    for bus in net.buses:  # KCL: Σ g − Σ f_out + Σ f_in = load
        row = np.zeros(nv)
        for k in range(nl):
            if net.a[k] == bus:
                row[nb + k] -= 1.0
            if net.b[k] == bus:
                row[nb + k] += 1.0
        for j, (gb, _, _) in enumerate(gens):
            if gb == bus:
                row[nb + nl + j] = 1.0
        a_eq.append(row)
        b_eq.append(loads.get(bus, 0.0))
    for k in range(nl):  # KVL: x f = θa − θb
        row = np.zeros(nv)
        row[nb + k] = net.x[k]
        row[col[net.a[k]]] -= 1.0
        row[col[net.b[k]]] += 1.0
        a_eq.append(row)
        b_eq.append(0.0)
    ref = np.zeros(nv)
    ref[0] = 1.0
    a_eq.append(ref)
    b_eq.append(0.0)
    bounds = (
        [(None, None)] * nb
        + [(-net.fba[k], net.fab[k]) for k in range(nl)]
        + [(0.0, p) for _, p, _ in gens]
    )
    cost = np.zeros(nv)
    for j, (_, _, c) in enumerate(gens):
        cost[nb + nl + j] = c
    res = linprog(cost, A_eq=np.asarray(a_eq), b_eq=b_eq, bounds=bounds, method="highs")
    assert res.status == 0, res.message
    return float(res.fun), np.asarray(res.x[nb : nb + nl])


# ── bug 1: parallel capacity = min_i tmax_i / s_i, not Σ tmax_i ────────────


def test_parallel_capacity_is_susceptance_share() -> None:
    """x = 1 and 2, tmax = 100 each: shares 2/3 and 1/3, so line 1 binds
    at a group flow of 150 MW (line 2 then carries 50), not 200."""
    g = _graph([1, 2], [_ln(10, 1, 2, 1.0, 100.0), _ln(11, 1, 2, 2.0, 100.0)])
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert len(sr.surviving_line_uids) == 1
    # x in p.u. on 100 MVA (V = 1 → 100·X): 100 ‖ 200 = 200/3
    assert sr.surviving_x[0] == pytest.approx(200.0 / 3.0)
    assert sr.surviving_fab[0] == pytest.approx(150.0)
    assert sr.surviving_fba[0] == pytest.approx(150.0)


def test_parallel_capacity_matches_max_transfer_lp() -> None:
    """Max transfer b1 → b2 solved on both networks: 150 MW each."""
    g = _graph([1, 2], [_ln(10, 1, 2, 1.0, 100.0), _ln(11, 1, 2, 2.0, 100.0)])
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    # cheap gen at b1, VOLL-priced gen at b2, 400 MW load at b2
    gens = [(1, 1000.0, 1.0), (2, 1000.0, 100.0)]
    loads = {2: 400.0}
    cost_full, f_full = _dcopf(_net_of_graph(g), gens, loads)
    cost_red, f_red = _dcopf(_net_of_result(sr), gens, loads)
    assert float(f_full.sum()) == pytest.approx(150.0)
    assert float(f_red.sum()) == pytest.approx(150.0)
    assert cost_red == pytest.approx(cost_full)


def test_parallel_capacity_directional_and_reversed_member() -> None:
    """A member written b2→b1 feeds the group's a→b from its tmax_ba."""
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0),
            {
                "uid": 11,
                "bus_a": 2,
                "bus_b": 1,
                "reactance": 1.0,
                "tmax_ab": 500.0,  # b2 → b1
                "tmax_ba": 30.0,  # b1 → b2
            },
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert (sr.surviving_a[0], sr.surviving_b[0]) == (1, 2)
    assert sr.surviving_fab[0] == pytest.approx(60.0)  # 2 · min(100, 30)
    assert sr.surviving_fba[0] == pytest.approx(200.0)  # 2 · min(100, 500)


def test_parallel_capacity_unlimited_member_never_binds() -> None:
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0),
            {"uid": 11, "bus_a": 1, "bus_b": 2, "reactance": 1.0},  # no tmax
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert sr.surviving_fab[0] == pytest.approx(200.0)
    g_inf = _graph(
        [1, 2],
        [
            {"uid": 10, "bus_a": 1, "bus_b": 2, "reactance": 1.0},
            {"uid": 11, "bus_a": 1, "bus_b": 2, "reactance": 2.0},
        ],
    )
    sr_inf = simplify_local(g_inf, injection_bus_uids=[1, 2])
    assert sr_inf.surviving_fab[0] == float("inf")


def test_parallel_capacity_exact_inside_a_mesh() -> None:
    """A parallel pair inside a loop: min-cost dispatch and the corridor
    flow are identical on the original and the simplified network."""
    lines = [
        _ln(10, 1, 2, 1.0, 100.0),
        _ln(11, 1, 2, 2.0, 100.0),
        _ln(12, 2, 3, 1.0, 1000.0),
        _ln(13, 1, 3, 3.0, 80.0),
    ]
    g = _graph([1, 2, 3], lines)
    sr = simplify_local(g, injection_bus_uids=[1, 2, 3])
    assert len(sr.surviving_line_uids) == 3
    gens = [(1, 1000.0, 10.0), (3, 1000.0, 50.0)]
    loads = {2: 300.0, 3: 100.0}
    cost_full, f_full = _dcopf(_net_of_graph(g), gens, loads)
    cost_red, f_red = _dcopf(_net_of_result(sr), gens, loads)
    assert cost_red == pytest.approx(cost_full)
    pos = {u: k for k, u in enumerate(sr.surviving_line_uids)}
    merged = next(u for u in sr.surviving_line_uids if u not in (12, 13))
    assert f_red[pos[merged]] == pytest.approx(f_full[0] + f_full[1])
    assert sr.surviving_fab[pos[merged]] == pytest.approx(150.0)
    # the old Σ tmax rule (200 MW) lets the corridor carry more cheap power
    # than the originals allow: a cheaper, infeasible dispatch
    old = _net_of_result(sr)
    old.fab[pos[merged]] = old.fba[pos[merged]] = 200.0
    cost_old, _ = _dcopf(old, gens, loads)
    assert cost_old < cost_full - 1.0


# ── the same check with gtopt itself (HiGHS) ───────────────────────────────


def _two_bus_case() -> dict[str, Any]:
    """b1 (cheap, 20 $/MWh) ═ x = 1 / x = 2, 100 MW each ═ b2 (35 $/MWh,
    400 MW load): l1 binds at a 150 MW transfer."""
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
            "name": "parallel_share",
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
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
                    "gcost": 35,
                    "capacity": 1000,
                },
            ],  # fmt: skip
            "demand_array": [{"uid": 1, "name": "d2", "bus": "b2", "lmax": [[400.0]]}],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l1",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "reactance": 1.0,
                    "tmax_ab": 100.0,
                    "tmax_ba": 100.0,
                },
                {
                    "uid": 2,
                    "name": "l2",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "reactance": 2.0,
                    "tmax_ab": 100.0,
                    "tmax_ba": 100.0,
                },
            ],  # fmt: skip
        },
    }


def _gtopt_solve(gtopt: str, raw: dict[str, Any], work: Path) -> tuple[float, float]:
    """(objective, total b1 → b2 line flow) of a gtopt HiGHS solve."""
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
    sol = pd.read_csv(work / "out" / "solution.csv")
    (flow_file,) = sorted((work / "out" / "Line").glob("flow_sol*.csv"))
    flows = pd.read_csv(flow_file)
    return float(sol["obj_value"].iloc[0]), float(flows["value"].sum())


@pytest.mark.integration
def test_gtopt_parallel_share_reduced_equals_full(tmp_path: Path) -> None:
    explicit = os.environ.get("GTOPT_BIN")
    gtopt = explicit if explicit and Path(explicit).exists() else shutil.which("gtopt")
    if gtopt is None:
        pytest.skip("GTOPT_BIN not set and `gtopt` not on PATH")
    raw = _two_bus_case()
    case = Case(raw=copy.deepcopy(raw))
    _index_buses(case)
    reduced = reduce_case(case, ReduceConfig(target_buses=2)).case.raw
    (line,) = reduced["system"]["line_array"]
    assert line["tmax_ab"] == pytest.approx(150.0)
    obj_full, f_full = _gtopt_solve(gtopt, raw, tmp_path / "full")
    obj_red, f_red = _gtopt_solve(gtopt, reduced, tmp_path / "red")
    assert f_full == pytest.approx(150.0)
    assert f_red == pytest.approx(150.0)
    # 150 · 20 + 250 · 35
    assert obj_full == pytest.approx(11750.0)
    assert obj_red == pytest.approx(obj_full, rel=1e-7)


# ── bug 2: LinDistFlow parallels merge only with equal r/x ─────────────────


def test_ldf_parallel_different_rx_stays_unmerged(
    caplog: pytest.LogCaptureFixture,
) -> None:
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0, resistance=0.1),
            _ln(11, 1, 2, 2.0, 100.0, resistance=0.5),
        ],
    )
    with caplog.at_level("INFO", logger="gtopt_reduce_network._local_simplify"):
        sr = simplify_local(g, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert sr.surviving_line_uids == [10, 11]
    assert sr.surviving_x == pytest.approx([100.0, 200.0])
    assert sr.surviving_fab == pytest.approx([100.0, 100.0])
    assert not sr.linemap
    assert sr.skipped_parallel == [[10, 11]]
    assert "differ in r/x" in caplog.text


def test_ldf_parallel_equal_rx_merges_exactly() -> None:
    """r/x = 0.1 on both: r_eq = 0.1 · x_eq exactly."""
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0, resistance=0.1),
            _ln(11, 1, 2, 2.0, 100.0, resistance=0.2),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert len(sr.surviving_line_uids) == 1
    assert sr.surviving_x[0] == pytest.approx(200.0 / 3.0)
    assert sr.surviving_r[0] == pytest.approx(0.1 * 200.0 / 3.0, rel=1e-12)
    assert sr.surviving_fab[0] == pytest.approx(150.0)
    assert not sr.skipped_parallel


def test_ldf_rx_tolerance_and_lossless_lines() -> None:
    """r = 0 on both is a match; r/x within 1e-6 relative is a match;
    r = 0 against r > 0 is not."""
    lossless = _graph([1, 2], [_ln(10, 1, 2, 1.0, 10.0), _ln(11, 1, 2, 3.0, 10.0)])
    sr = simplify_local(lossless, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert len(sr.surviving_line_uids) == 1
    close = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 10.0, resistance=0.1),
            _ln(11, 1, 2, 1.0, 10.0, resistance=0.1 * (1.0 + 5e-7)),
        ],
    )
    sr = simplify_local(close, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert len(sr.surviving_line_uids) == 1
    mixed = _graph(
        [1, 2],
        [_ln(10, 1, 2, 1.0, 10.0), _ln(11, 1, 2, 1.0, 10.0, resistance=0.01)],
    )
    sr = simplify_local(mixed, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert sr.surviving_line_uids == [10, 11]


def test_ldf_merges_the_matching_subset() -> None:
    """Three parallels, two with r/x = 0.1 and one with 0.5: the pair
    merges, the odd one stays parallel to the equivalent."""
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0, resistance=0.1),
            _ln(11, 1, 2, 1.0, 100.0, resistance=0.5),
            _ln(12, 1, 2, 2.0, 100.0, resistance=0.2),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert len(sr.surviving_line_uids) == 2
    assert 11 in sr.surviving_line_uids
    (merged,) = [u for u in sr.surviving_line_uids if u != 11]
    assert sorted(r.original_line_uid for r in sr.linemap) == [10, 12]
    assert {r.equivalent_line_uid for r in sr.linemap} == {merged}
    assert sr.skipped_parallel == [sorted([11, merged])]


def test_dc_case_keeps_loss_energy_r_eq() -> None:
    """Pure DC: r/x may differ; r_eq = x_eq² Σ r_i/x_i² (losses only)."""
    g = _graph(
        [1, 2],
        [
            _ln(10, 1, 2, 1.0, 100.0, resistance=0.1),
            _ln(11, 1, 2, 2.0, 100.0, resistance=0.5),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert len(sr.surviving_line_uids) == 1
    x_eq = 200.0 / 3.0
    assert sr.surviving_r[0] == pytest.approx(x_eq**2 * (10 / 100**2 + 50 / 200**2))


def _ldf_case(model_where: str) -> Case:
    raw = _two_bus_case()
    if model_where == "model_options":
        raw["options"]["model_options"]["network_model"] = "lindistflow"
    elif model_where == "options":
        raw["options"]["network_model"] = "LinDistFlow"
    elif model_where == "bus":
        raw["system"]["bus_array"][1]["network_model"] = "lindistflow"
    raw["system"]["line_array"][0]["resistance"] = 0.1
    raw["system"]["line_array"][1]["resistance"] = 0.5
    case = Case(raw=raw)
    _index_buses(case)
    return case


@pytest.mark.parametrize("where", ["model_options", "options", "bus"])
def test_reduce_case_detects_lindistflow(where: str) -> None:
    result = reduce_case(_ldf_case(where), ReduceConfig(target_buses=2))
    assert result.skipped_parallel == [[1, 2]]
    assert not any(r.rule == "parallel-merge" for r in result.linemap)


def test_reduce_case_dc_merges_different_rx() -> None:
    result = reduce_case(_ldf_case("none"), ReduceConfig(target_buses=2))
    assert not result.skipped_parallel
    assert is_lindistflow_case(_ldf_case("none")) is False


def test_cli_summary_reports_skipped_parallels(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    path = tmp_path / "ldf.json"
    path.write_text(json.dumps(_ldf_case("model_options").raw), encoding="utf-8")
    out = tmp_path / "ldf_reduced.json"
    with pytest.raises(SystemExit) as excinfo:
        main(["reduce", str(path), "-K", "2", "-o", str(out), "--summary"])
    assert excinfo.value.code == 0
    assert "parallel groups left unmerged" in capsys.readouterr().err


# ── bug 3: zero-impedance ties and non-finite reactances ───────────────────


def _raw_graph(
    buses: list[int],
    lines: list[tuple[int, int, int, float, float, float]],
) -> LineGraph:
    """A LineGraph straight from (uid, a, b, x, r, cap) rows — x = 0 (a
    tie) cannot come out of ``build_line_graph``, which makes it DC."""
    index = {u: i for i, u in enumerate(buses)}
    return LineGraph(
        bus_uids=list(buses),
        bus_index=index,
        line_uids=[ln[0] for ln in lines],
        line_a=np.asarray([index[ln[1]] for ln in lines], dtype=np.int64),
        line_b=np.asarray([index[ln[2]] for ln in lines], dtype=np.int64),
        line_x=np.asarray([ln[3] for ln in lines], dtype=float),
        line_r=np.asarray([ln[4] for ln in lines], dtype=float),
        line_fab=np.asarray([ln[5] for ln in lines], dtype=float),
        line_fba=np.asarray([ln[5] for ln in lines], dtype=float),
    )


def test_parallel_group_with_a_tie_is_a_tie() -> None:
    """tie (x = 0, 50 MW) ‖ line (x = 1, 100 MW): equal angles, the line
    carries nothing, the tie's 50 MW is the group capacity."""
    g = _raw_graph([1, 2], [(10, 1, 2, 0.0, 0.0, 50.0), (11, 1, 2, 1.0, 0.1, 100.0)])
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert len(sr.surviving_line_uids) == 1
    assert sr.surviving_x == [0.0]
    assert sr.surviving_r == [0.0]
    assert sr.surviving_fab == pytest.approx([50.0])
    assert sr.surviving_fba == pytest.approx([50.0])
    gens = [(1, 1000.0, 1.0), (2, 1000.0, 100.0)]
    loads = {2: 400.0}
    cost_full, f_full = _dcopf(_net_of_graph(g), gens, loads)
    cost_red, f_red = _dcopf(_net_of_result(sr), gens, loads)
    assert f_full[1] == pytest.approx(0.0, abs=1e-9)  # the line is shorted
    assert float(f_red.sum()) == pytest.approx(float(f_full.sum()))
    assert cost_red == pytest.approx(cost_full)


def test_parallel_ties_add_capacity_and_parallel_resistance() -> None:
    g = _raw_graph(
        [1, 2],
        [
            (10, 1, 2, 0.0, 0.01, 50.0),
            (11, 1, 2, 0.0, 0.02, 30.0),
            (12, 1, 2, 2.0, 0.0, 999.0),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 2])
    assert sr.surviving_x == [0.0]
    assert sr.surviving_fab == pytest.approx([80.0])
    assert sr.surviving_r == pytest.approx([1.0 / (100.0 + 50.0)])


def test_series_through_a_tie() -> None:
    """b1 ── tie ── b2 (bare) ── line ── b3: x = x_line, cap = min."""
    g = _raw_graph([1, 2, 3], [(10, 1, 2, 0.0, 0.0, 40.0), (11, 2, 3, 2.0, 0.3, 100.0)])
    sr = simplify_local(g, injection_bus_uids=[1, 3])
    assert sr.eliminated_buses == [2]
    assert sr.surviving_x == pytest.approx([2.0])
    assert sr.surviving_r == pytest.approx([0.3])
    assert sr.surviving_fab == pytest.approx([40.0])


def test_ldf_never_merges_a_tie() -> None:
    g = _raw_graph([1, 2], [(10, 1, 2, 0.0, 0.0, 50.0), (11, 1, 2, 1.0, 0.0, 100.0)])
    sr = simplify_local(g, injection_bus_uids=[1, 2], require_equal_rx=True)
    assert sr.surviving_line_uids == [10, 11]
    assert sr.skipped_parallel == [[10, 11]]


@pytest.mark.parametrize("bad_x", [float("inf"), -1.0, float("nan")])
def test_non_finite_or_negative_x_is_never_merged(bad_x: float) -> None:
    g = _raw_graph(
        [1, 2, 3],
        [
            (10, 1, 2, bad_x, 0.0, 50.0),
            (11, 1, 2, 1.0, 0.0, 100.0),
            (12, 2, 3, 1.0, 0.0, 100.0),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 3])
    # no parallel merge with the bad line, and b2 (degree 3) stays
    assert sr.surviving_line_uids == [10, 11, 12]
    assert sr.surviving_fab == pytest.approx([50.0, 100.0, 100.0])
    chain = _raw_graph(
        [1, 2, 3], [(10, 1, 2, bad_x, 0.0, 50.0), (11, 2, 3, 1.0, 0.0, 100.0)]
    )
    sr = simplify_local(chain, injection_bus_uids=[1, 3])
    assert not sr.eliminated_buses
    assert sr.surviving_line_uids == [10, 11]


# ── bug 4: series guard, untouchable buses, frozen lines ───────────────────


def _chain() -> LineGraph:
    """b1 ── l10 ── b2 (bare) ── l11 ── b3."""
    return _raw_graph(
        [1, 2, 3], [(10, 1, 2, 1.0, 0.1, 100.0), (11, 2, 3, 2.0, 0.2, 80.0)]
    )


def test_series_merge_baseline() -> None:
    sr = simplify_local(_chain(), injection_bus_uids=[1, 3])
    assert sr.eliminated_buses == [2]
    assert sr.surviving_x == pytest.approx([3.0])
    assert sr.surviving_r == pytest.approx([0.3])
    assert sr.surviving_fab == pytest.approx([80.0])


def test_no_series_merge_through_a_transformer(
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level("INFO", logger="gtopt_reduce_network._local_simplify"):
        sr = simplify_local(
            _chain(), injection_bus_uids=[1, 3], series_barrier_line_uids=[11]
        )
    assert not sr.eliminated_buses
    assert sr.surviving_line_uids == [10, 11]
    assert sr.series_blocked_buses == [2]
    assert "crosses a transformer" in caplog.text


@pytest.mark.parametrize(
    ("kv", "merged"),
    [
        ({10: 220.0, 11: 110.0}, False),  # two levels
        ({10: 220.0, 11: 225.0}, True),  # within 5 %
        ({10: 220.0}, True),  # one level unknown
        ({}, True),
    ],
)
def test_series_merge_voltage_levels(kv: dict[int, float], merged: bool) -> None:
    sr = simplify_local(_chain(), injection_bus_uids=[1, 3], line_kv=kv)
    assert (sr.eliminated_buses == [2]) is merged
    assert (sr.series_blocked_buses == [2]) is not merged


def test_parallel_transformers_merge_but_block_series() -> None:
    """Two parallel transformers b1 ═ b2 merge (DC-exact), but the
    equivalent is still a transformer: no series merge with l12."""
    g = _raw_graph(
        [1, 2, 3],
        [
            (10, 1, 2, 1.0, 0.0, 100.0),
            (11, 1, 2, 1.0, 0.0, 100.0),
            (12, 2, 3, 1.0, 0.0, 100.0),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 3], series_barrier_line_uids=[10, 11])
    assert len(sr.surviving_line_uids) == 2
    assert not sr.eliminated_buses
    assert sr.series_blocked_buses == [2]


def test_parallel_merge_keeps_voltage_level_for_series_guard() -> None:
    """Two 220 kV parallels merged, then the chain to a 66 kV line: kept."""
    g = _raw_graph(
        [1, 2, 3],
        [
            (10, 1, 2, 1.0, 0.0, 100.0),
            (11, 1, 2, 1.0, 0.0, 100.0),
            (12, 2, 3, 1.0, 0.0, 100.0),
        ],
    )
    sr = simplify_local(
        g, injection_bus_uids=[1, 3], line_kv={10: 220.0, 11: 220.0, 12: 66.0}
    )
    assert len(sr.surviving_line_uids) == 2
    assert sr.series_blocked_buses == [2]


def test_frozen_lines_never_merge() -> None:
    g = _raw_graph(
        [1, 2, 3],
        [
            (10, 1, 2, 1.0, 0.0, 100.0),
            (11, 1, 2, 1.0, 0.0, 100.0),
            (12, 2, 3, 1.0, 0.0, 100.0),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 3], frozen_line_uids=[11])
    # no parallel merge with the frozen l11 → b2 has degree 3 → kept
    assert sr.surviving_line_uids == [10, 11, 12]
    chain = simplify_local(_chain(), injection_bus_uids=[1, 3], frozen_line_uids=[10])
    assert not chain.eliminated_buses


def test_linemap_is_consistent() -> None:
    """Following the linemap rows of each original line ends on the
    surviving line that absorbs it; every original is carried once."""
    g = _raw_graph(
        [1, 2, 3, 4, 5],
        [
            (10, 1, 2, 1.0, 0.0, 100.0),
            (11, 1, 2, 2.0, 0.0, 100.0),
            (12, 2, 3, 1.0, 0.0, 100.0),
            (13, 3, 4, 1.0, 0.0, 50.0),
            (14, 3, 4, 1.0, 0.0, 50.0),
            (15, 4, 5, 1.0, 0.0, 70.0),
            (16, 1, 5, 4.0, 0.0, 90.0),
        ],
    )
    sr = simplify_local(g, injection_bus_uids=[1, 5])
    final: dict[int, int] = {}
    for row in sr.linemap:  # rows are appended in merge order
        assert row.equivalent_line_uid is not None
        final[row.original_line_uid] = row.equivalent_line_uid
    carried = {
        orig: surv
        for surv, absorbed in zip(sr.surviving_line_uids, sr.surviving_absorbed)
        for orig in absorbed
    }
    assert sorted(carried) == [10, 11, 12, 13, 14, 15, 16]
    for orig, surv in carried.items():
        assert final.get(orig, orig) == surv
    for tree, absorbed in zip(sr.surviving_trees, sr.surviving_absorbed):
        assert tree.leaf_uids() == absorbed


# ── reduce_case: which lines / buses local simplify may touch ──────────────


def _reduce_raw(
    lines: list[dict[str, Any]],
    buses: list[dict[str, Any]] | None = None,
    extra: dict[str, Any] | None = None,
) -> Any:
    raw: dict[str, Any] = {
        "options": {},
        "simulation": {},
        "system": {
            "bus_array": buses or [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "line_array": lines,
            "generator_array": [{"uid": 1, "bus": "b1", "capacity": 500}],
            "demand_array": [{"uid": 1, "bus": "b3", "lmax": 100}],
            **(extra or {}),
        },
    }
    case = Case(raw=raw)
    _index_buses(case)
    return reduce_case(case, ReduceConfig(target_buses=3))


def _chain_lines(**kw11: Any) -> list[dict[str, Any]]:
    return [
        _ln(10, "b1", "b2", 0.1, 100.0),
        _ln(11, "b2", "b3", 0.2, 100.0, **kw11),
    ]


def test_reduce_case_series_merges_a_bare_bus() -> None:
    assert _reduce_raw(_chain_lines()).eliminated_buses == [2]


@pytest.mark.parametrize(
    "kw11",
    [
        {"type": "transformer"},
        {"tap_ratio": 1.02},  # transformer + frozen
        {"phase_shift_deg": 5.0},
        {"tap_ratio_min": 0.9, "tap_ratio_max": 1.1},
        {"shunt_q": 2.0},
        {"switchable": True},
        {"ldf_rating_factor": 0.9},
        {"tap_ratio": "tap_ratio"},  # scheduled tap
    ],
)
def test_reduce_case_no_series_merge_across(kw11: dict[str, Any]) -> None:
    assert not _reduce_raw(_chain_lines(**kw11)).eliminated_buses


def test_reduce_case_neutral_tap_is_not_frozen() -> None:
    """A neutral tap (1.0, 0 deg) does not freeze the line: it merges in
    parallel, but stays a transformer, so the chain through b2 is kept."""
    lines = [
        _ln(10, "b1", "b2", 0.1, 100.0),
        _ln(12, "b1", "b2", 0.1, 100.0, tap_ratio=1.0, phase_shift_deg=0.0),
        _ln(11, "b2", "b3", 0.2, 100.0),
    ]
    assert _is_frozen_line({"tap_ratio": 1.0, "phase_shift_deg": 0}) is False
    result = _reduce_raw(lines)
    assert any(r.rule == "parallel-merge" for r in result.linemap)
    assert not result.eliminated_buses


def test_reduce_case_no_series_merge_across_bus_voltage_levels() -> None:
    """b1, b2 at 220 kV, b3 at 110 kV: l11 is a transformer by its bus
    voltages, so b2 stays."""
    buses = [
        {"uid": 1, "name": "b1", "voltage": 220.0},
        {"uid": 2, "name": "b2", "voltage": 220.0},
        {"uid": 3, "name": "b3", "voltage": 110.0},
    ]
    assert not _reduce_raw(_chain_lines(), buses=buses).eliminated_buses


def test_reduce_case_no_series_merge_across_line_voltages() -> None:
    lines = [
        _ln(10, "b1", "b2", 0.1, 100.0, voltage=220.0),
        _ln(11, "b2", "b3", 0.2, 100.0, voltage=66.0),
    ]
    assert not _reduce_raw(lines).eliminated_buses


def test_reduce_case_frozen_parallel_not_merged() -> None:
    lines = [
        _ln(10, "b1", "b2", 0.1, 100.0),
        _ln(12, "b1", "b2", 0.1, 100.0, tap_ratio=0.95),
        _ln(11, "b2", "b3", 0.2, 100.0),
    ]
    result = _reduce_raw(lines)
    assert not any(r.rule == "parallel-merge" for r in result.linemap)
    assert not result.eliminated_buses


@pytest.mark.parametrize(
    "bus2",
    [
        {"reference_theta": 0.0},
        {"reference_voltage": 1.0},
        {"vmin_pu": 0.95},
        {"vmax_pu": 1.05},
        {"shunt_q": 1.0},
    ],
)
def test_reduce_case_bus_with_voltage_attribute_is_kept(bus2: dict[str, Any]) -> None:
    buses = [
        {"uid": 1, "name": "b1"},
        {"uid": 2, "name": "b2", **bus2},
        {"uid": 3, "name": "b3"},
    ]
    assert not _reduce_raw(_chain_lines(), buses=buses).eliminated_buses


@pytest.mark.parametrize(
    "extra",
    [
        {"capacitor_array": [{"uid": 1, "bus": "b2", "q_step": 1.0}]},
        {"battery_array": [{"uid": 1, "bus": None}, {"uid": 2, "bus": "b2"}]},
        {"gas_compressor_array": [{"uid": 1, "bus": 2}]},
    ],
)
def test_reduce_case_bus_with_an_element_is_kept(extra: dict[str, Any]) -> None:
    assert not _reduce_raw(_chain_lines(), extra=extra).eliminated_buses
