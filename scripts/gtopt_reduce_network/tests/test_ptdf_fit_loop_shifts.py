# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reactance-rule ptdf-fit`` and ``loop-shifts``.
The fixture is a 7-bus ring (three 2-bus groups A, B, C on a loop, plus a
radial bus 7 on group C): the reduced network is a triangle A-B-C (three
corridors on a loop, fitted) and the bridge C-7 (not fitted).  Its
"solutions" are lossless DC flows of the full network written as gtopt
long parquet tables.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from gtopt_reduce_network import _cascade_run
from gtopt_reduce_network._dc_model import DcNetwork
from gtopt_reduce_network._io import Case, load_case, save_case
from gtopt_reduce_network._loop_shifts import (
    apply_loop_shifts,
    calibrate_loop_shifts,
    full_dc_network,
    full_injections,
    shift_report,
)
from gtopt_reduce_network._network_map import errors, verify_network_map
from gtopt_reduce_network._ptdf_fit import (
    ReducedEdges,
    block_durations,
    fit_reactances,
    parse_block_list,
    read_line_flows,
    read_long_table,
    sample_weights,
    select_samples,
)
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network.main import main

GROUPS = {1: "A", 2: "A", 3: "B", 4: "B", 5: "C", 6: "C", 7: "D"}
#: (uid, bus_a, bus_b, x [p.u. on 100 MVA])
LINES = (
    (1, 1, 2, 0.02),
    (2, 2, 3, 0.10),
    (3, 3, 4, 0.03),
    (4, 4, 5, 0.08),
    (5, 5, 6, 0.02),
    (6, 6, 1, 0.12),
    (7, 2, 5, 0.30),  # chord: A-C has two parallel members
    (8, 6, 7, 0.05),  # radial: bridge C-D
)
GEN_BUS = {1: 1, 2: 4}
DEM_BUS = {1: 3, 2: 5, 3: 7}
N_STAGES = 4


def _case() -> dict[str, Any]:
    return {
        "options": {"output_format": "parquet"},
        "simulation": {
            "block_array": [
                {"uid": s, "duration": 1.0 + (s % 2)} for s in range(1, N_STAGES + 1)
            ],
            "stage_array": [
                {"uid": s, "first_block": s - 1, "count_block": 1}
                for s in range(1, N_STAGES + 1)
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, 8)],
            "line_array": [
                {
                    "uid": u,
                    "bus_a": f"b{a}",
                    "bus_b": f"b{b}",
                    "reactance": x,
                    "tmax_ab": 500,
                    "tmax_ba": 500,
                }
                for u, a, b, x in LINES
            ],
            "generator_array": [
                {"uid": g, "bus": f"b{b}", "pmax": 500, "gcost": 10.0 * g}
                for g, b in GEN_BUS.items()
            ],
            "demand_array": [
                {"uid": d, "bus": f"b{b}", "lmax": 100} for d, b in DEM_BUS.items()
            ],
        },
    }


def _dispatch(stage: int) -> tuple[dict[int, float], dict[int, float]]:
    """Generation and load [MW] of a stage (balanced)."""
    load = {1: 60.0 + 10 * stage, 2: 40.0 + 5 * stage, 3: 20.0}
    g1 = 100.0 + 20 * stage
    return {1: g1, 2: sum(load.values()) - g1}, load


def _long(rows: list[tuple[int, int, float]]) -> pd.DataFrame:
    return pd.DataFrame(
        {
            "scenario": [1] * len(rows),
            "stage": [r[0] for r in rows],
            "block": [r[0] for r in rows],
            "uid": [r[1] for r in rows],
            "value": [r[2] for r in rows],
        }
    )


def _write(path: Path, df: pd.DataFrame) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df.to_parquet(path, index=False)


def _full_net() -> DcNetwork:
    return DcNetwork.from_reactance(
        7,
        np.array([a - 1 for _, a, _, _ in LINES]),
        np.array([b - 1 for _, _, b, _ in LINES]),
        np.array([x for *_, x in LINES]),
    )


def _write_solution(out: Path, *, split_flow: bool = False) -> None:
    """A full-case gtopt output of the stage dispatches."""
    net = _full_net()
    gen_rows, load_rows, flow_rows = [], [], []
    for s in range(1, N_STAGES + 1):
        gen, load = _dispatch(s)
        p = np.zeros(7)
        for g, mw in gen.items():
            p[GEN_BUS[g] - 1] += mw
            gen_rows.append((s, g, mw))
        for d, mw in load.items():
            p[DEM_BUS[d] - 1] -= mw
            load_rows.append((s, d, mw))
        for (uid, *_), f in zip(LINES, net.flows(p)[0]):
            flow_rows.append((s, uid, float(f)))
    _write(out / "Generator" / "generation_sol.parquet", _long(gen_rows))
    _write(out / "Demand" / "load_sol.parquet", _long(load_rows))
    if split_flow:
        pos = [(s, u, max(f, 0.0)) for s, u, f in flow_rows]
        neg = [(s, u, max(-f, 0.0)) for s, u, f in flow_rows]
        _write(out / "Line" / "flowp_sol.parquet", _long(pos))
        _write(out / "Line" / "flown_sol.parquet", _long(neg))
    else:
        _write(out / "Line" / "flow_sol.parquet", _long(flow_rows))


@pytest.fixture(name="ring")
def _ring(tmp_path: Path) -> tuple[Case, Path]:
    path = tmp_path / "ring.json"
    path.write_text(json.dumps(_case()), encoding="utf-8")
    _write_solution(tmp_path / "full_out")
    return load_case(path), tmp_path


# ---------------------------------------------------------------------------
# DC model
# ---------------------------------------------------------------------------


def test_dc_model_kcl_ptdf_and_shift_response() -> None:
    net = _full_net()
    p = np.array([150.0, 0.0, -70.0, 30.0, -60.0, 0.0, -50.0])
    f = net.flows(p)[0]
    assert net.incidence().T @ f == pytest.approx(p, abs=1e-9)
    assert net.ptdf() @ p == pytest.approx(f)
    # the radial line carries its bus's load whatever the reactances
    assert f[7] == pytest.approx(50.0)
    phi = np.radians(np.array([0, 3.0, 0, 0, -2.0, 0, 0, 0]))
    assert net.flows(p, phi)[0] - f == pytest.approx(net.shift_response() @ phi)
    # a shift on a bridge moves nothing; shifts never break KCL
    assert net.shift_response()[:, 7] == pytest.approx(np.zeros(8), abs=1e-9)
    assert net.incidence().T @ net.flows(p, phi)[0] == pytest.approx(p, abs=1e-9)
    # M = B K Z Kᵀ: identity on the bridge column
    assert net.loop_matrix()[7, 7] == pytest.approx(1.0)


def test_dc_model_grounds_each_island() -> None:
    net = DcNetwork.from_reactance(4, np.array([0, 2]), np.array([1, 3]), np.ones(2))
    f = net.flows(np.array([10.0, -10.0, -5.0, 5.0]))[0]
    assert f == pytest.approx([10.0, -5.0])


# ---------------------------------------------------------------------------
# reading a solution
# ---------------------------------------------------------------------------


def test_read_line_flows_flow_sol_and_split(tmp_path: Path) -> None:
    _write_solution(tmp_path / "a")
    _write_solution(tmp_path / "b", split_flow=True)
    fa = read_line_flows(tmp_path / "a")
    fb = read_line_flows(tmp_path / "b")
    pd.testing.assert_frame_equal(fa, fb.reindex(columns=fa.columns), atol=1e-9)
    assert list(fa.index.names) == ["scenario", "stage", "block"]
    with pytest.raises(FileNotFoundError, match="flow_sol"):
        read_line_flows(tmp_path / "missing")
    bad = tmp_path / "bad.parquet"
    pd.DataFrame({"x": [1]}).to_parquet(bad)
    with pytest.raises(ValueError, match="long"):
        read_long_table(bad)
    # flowp without flown
    only = tmp_path / "c"
    _write_solution(only, split_flow=True)
    (only / "Line" / "flown_sol.parquet").unlink()
    assert (read_line_flows(only).to_numpy() >= 0).all()


def test_parse_select_and_weights(ring: tuple[Case, Path]) -> None:
    case, root = ring
    assert parse_block_list("1-3, 5,") == [1, 2, 3, 5]
    with pytest.raises(ValueError, match="empty"):
        parse_block_list(" , ")
    flows = read_line_flows(root / "full_out")
    assert len(select_samples(flows, [2, 3])) == 2
    assert select_samples(flows, None) is flows
    with pytest.raises(ValueError, match="no flow samples"):
        select_samples(flows, [99])
    dur = block_durations(case.raw)
    assert dur == {1: 2.0, 2: 1.0, 3: 2.0, 4: 1.0}
    w = sample_weights(flows, dur, "duration")
    assert w.mean() == pytest.approx(1.0)
    assert w[0] == pytest.approx(2 * w[1])
    assert sample_weights(flows, dur, "uniform") == pytest.approx(np.ones(4))
    with pytest.raises(ValueError):
        sample_weights(flows, dur, "nope")


# ---------------------------------------------------------------------------
# the fit
# ---------------------------------------------------------------------------


def test_fit_recovers_the_generating_reactances() -> None:
    """Targets from a known triangle: the fit finds its reactances."""
    a, b = np.array([0, 1, 2]), np.array([1, 2, 0])
    x_true = np.array([0.05, 0.2, 0.1])
    true = DcNetwork.from_reactance(3, a, b, x_true)
    rng = np.random.default_rng(7)
    p = rng.normal(size=(6, 3)) * 100
    p -= p.mean(axis=1, keepdims=True)
    targets = true.flows(p)
    edges = ReducedEdges(
        nodes=[1, 2, 3],
        uids=[10, 11, 12],
        a=a,
        b=b,
        x0=np.array([0.1, 0.1, 0.1]),
        fitted=np.array([True, True, True]),
    )
    res = fit_reactances(
        edges, targets, np.ones(6), regularization_mw=0.0, max_decades=2.0
    )
    assert res.rms_before_mw > 1.0
    assert res.rms_after_mw < 1e-6
    # a DC network sees reactance RATIOS only: compare normalised
    assert res.x / res.x[0] == pytest.approx(x_true / x_true[0], rel=1e-5)
    assert res.n_fitted == 3
    assert [c["uid"] for c in res.per_edge] == [10, 11, 12]
    with pytest.raises(ValueError):
        fit_reactances(edges, targets, np.ones(6), max_decades=0.0)


def test_fit_bounds_and_floor() -> None:
    a, b = np.array([0, 1, 2]), np.array([1, 2, 0])
    true = DcNetwork.from_reactance(3, a, b, np.array([0.01, 1.0, 1.0]))
    p = np.array([[100.0, -50.0, -50.0], [-80.0, 100.0, -20.0]])
    edges = ReducedEdges(
        nodes=[1, 2, 3],
        uids=[1, 2, 3],
        a=a,
        b=b,
        x0=np.array([0.0015, 1.0, 1.0]),
        fitted=np.array([True, True, False]),
    )
    res = fit_reactances(edges, true.flows(p), np.ones(2), regularization_mw=0.0)
    assert res.x[2] == pytest.approx(1.0)  # not fitted
    assert res.x[0] >= 1e-3 * (1 - 1e-9)  # X_FLOOR_PU
    assert 0.1 <= res.x[1] <= 10.0 * (1 + 1e-9)  # one decade


def test_fit_with_nothing_on_a_loop() -> None:
    edges = ReducedEdges(
        nodes=[1, 2],
        uids=[1],
        a=np.array([0]),
        b=np.array([1]),
        x0=np.array([0.1]),
        fitted=np.array([False]),
    )
    res = fit_reactances(edges, np.array([[10.0]]), np.ones(1))
    assert res.status.startswith("nothing to fit")
    assert res.rms_after_mw == pytest.approx(0.0, abs=1e-9)


def test_reduce_config_rule_and_default_dict(tmp_path: Path) -> None:
    default = ReduceConfig(target_buses=3).as_dict()
    assert not any(k.startswith("fit_") for k in default)
    with pytest.raises(ValueError, match="fit_flows_dir"):
        ReduceConfig(target_buses=3, reactance_rule="ptdf-fit")
    with pytest.raises(ValueError, match="reactance_rule"):
        ReduceConfig(target_buses=3, reactance_rule="magic")
    fit = ReduceConfig(
        target_buses=3, reactance_rule="ptdf-fit", fit_flows_dir=str(tmp_path)
    ).as_dict()
    assert fit["fit_flows_dir"] == str(tmp_path)
    assert fit["fit_max_decades"] == pytest.approx(1.0)


def _reduce(case: Case, root: Path, **kw: Any):
    cfg = ReduceConfig(target_buses=0, bus_groups=dict(GROUPS), **kw)
    return reduce_case(case, cfg)


def test_reduce_ptdf_fit_improves_corridor_flows(ring: tuple[Case, Path]) -> None:
    case, root = ring
    sp = _reduce(case, root)
    fit = _reduce(
        case,
        root,
        reactance_rule="ptdf-fit",
        fit_flows_dir=str(root / "full_out"),
        fit_blocks=(1, 2, 3),
        fit_regularization_mw=0.0,
    )
    assert sp.ptdf_fit_report is None
    rep = fit.ptdf_fit_report
    assert rep is not None
    assert rep["n_samples"] == 3
    assert rep["n_fitted"] == 3  # the triangle; not the bridge C-D
    assert rep["rms_error_after_mw"] < 0.2 * rep["rms_error_before_mw"]
    by_uid = {c["uid"]: c for c in rep["corridor_array"]}
    bridge = [c for c in by_uid.values() if not c["fitted"]]
    assert len(bridge) == 1
    assert bridge[0]["x_pu"] == pytest.approx(bridge[0]["x0_pu"])
    # R keeps its R/X; capacities are untouched; the map stays valid
    # without the parallel-reactance check
    issues = verify_network_map(
        case,
        fit.case,
        fit.busmap,
        fit.linemap,
        fit.aggregator,
        check_reactance=False,
    )
    assert not errors(issues)
    strict = verify_network_map(case, fit.case, fit.busmap, fit.linemap, fit.aggregator)
    assert any(i.rule == "A3" for i in errors(strict))


# ---------------------------------------------------------------------------
# loop shifts
# ---------------------------------------------------------------------------


def _reduced_on_disk(case: Case, root: Path) -> tuple[Case, Path, dict[int, int]]:
    res = _reduce(case, root)
    path = root / "red" / "reduced.json"
    path.parent.mkdir(parents=True)
    save_case(res.case, path)
    busmap = {r.original_bus_uid: r.cluster_bus_uid for r in res.busmap}
    return load_case(path), path, busmap


def test_full_injections_balance(ring: tuple[Case, Path]) -> None:
    case, root = ring
    inj = full_injections(case, root / "full_out")
    assert inj.sum(axis=1).abs().max() == pytest.approx(0.0, abs=1e-9)
    net, graph = full_dc_network(case)
    assert net.n_nodes == graph.n_buses == 7


def test_full_injections_spread_an_imbalance(ring: tuple[Case, Path]) -> None:
    case, root = ring
    out = root / "unbalanced"
    _write(
        out / "Generator" / "generation_sol.parquet",
        _long([(1, 1, 130.0), (1, 2, 0.0)]),
    )
    _write(out / "Demand" / "load_sol.parquet", _long([(1, 1, 60.0), (1, 2, 60.0)]))
    inj = full_injections(case, out)
    assert inj.sum(axis=1).iloc[0] == pytest.approx(0.0, abs=1e-9)
    _write(out / "Demand" / "load_sol.parquet", _long([(1, 9, 1.0)]))
    with pytest.raises(ValueError, match="demand 9"):
        full_injections(case, out)
    _write(out / "Generator" / "generation_sol.parquet", _long([(1, 9, 1.0)]))
    with pytest.raises(ValueError, match="generator 9"):
        full_injections(case, out)


def test_loop_shifts_close_the_corridor_error(ring: tuple[Case, Path]) -> None:
    case, root = ring
    red, path, busmap = _reduced_on_disk(case, root)
    res = calibrate_loop_shifts(
        case, red, busmap, root / "full_out", case_dir=path.parent
    )
    assert res.rms_before_mw > 1.0
    # one block per stage: a per-stage shift reproduces it exactly
    assert res.rms_after_mw == pytest.approx(0.0, abs=1e-6)
    assert sorted(res.shifts_deg) == [1, 2, 3, 4]
    sched = apply_loop_shifts(red, res, path.parent)
    assert sched == path.parent / "Line" / "phase_shift_deg_loopshift.parquet"
    df = pd.read_parquet(sched)
    assert list(df.columns) == ["stage", "uid", "value"]
    assert str(df["stage"].dtype) == "int32"
    shifted = [ln for ln in red.array("line_array") if "phase_shift_deg" in ln]
    assert {int(ln["uid"]) for ln in shifted} == set(res.shifted_lines)
    assert all(ln["phase_shift_deg"] == "phase_shift_deg_loopshift" for ln in shifted)
    # re-calibrating on the same dispatch keeps the shifts (cumulative)
    again = calibrate_loop_shifts(
        case, red, busmap, root / "full_out", case_dir=path.parent
    )
    assert again.rms_before_mw == pytest.approx(0.0, abs=1e-6)
    for s, by_uid in res.shifts_deg.items():
        assert again.shifts_deg[s] == pytest.approx(by_uid)
    rep = shift_report(res, "loopshift", 1.0)
    assert len(rep["stage_array"]) == 4
    json.dumps(rep)


def test_loop_shifts_damping(ring: tuple[Case, Path]) -> None:
    case, root = ring
    red, _, busmap = _reduced_on_disk(case, root)
    full = calibrate_loop_shifts(case, red, busmap, root / "full_out")
    half = calibrate_loop_shifts(case, red, busmap, root / "full_out", damping=0.5)
    for s, by_uid in full.shifts_deg.items():
        for uid, deg in by_uid.items():
            assert half.shifts_deg[s][uid] == pytest.approx(0.5 * deg)
    with pytest.raises(ValueError, match="damping"):
        calibrate_loop_shifts(case, red, busmap, root / "full_out", damping=0.0)


def test_loop_shifts_respect_a_fixed_shift(ring: tuple[Case, Path]) -> None:
    case, root = ring
    red, _, busmap = _reduced_on_disk(case, root)
    first = red.array("line_array")[0]
    first["phase_shift_deg"] = 1.5
    res = calibrate_loop_shifts(case, red, busmap, root / "full_out")
    assert int(first["uid"]) not in res.shifted_lines


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def _run_main(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        main(argv)
    return int(exc.value.code or 0)


def _groups_csv(root: Path) -> Path:
    path = root / "groups.csv"
    path.write_text(
        "bus,group\n" + "".join(f"{b},{g}\n" for b, g in GROUPS.items()),
        encoding="utf-8",
    )
    return path


def test_cli_reduce_ptdf_fit_and_loop_shifts(
    ring: tuple[Case, Path], capsys: pytest.CaptureFixture[str]
) -> None:
    _, root = ring
    groups = _groups_csv(root)
    out = root / "cli" / "r.json"
    rc = _run_main(
        [
            "reduce",
            str(root / "ring.json"),
            "--bus-groups",
            str(groups),
            "--reactance-rule",
            "ptdf-fit",
            "--fit-flows",
            str(root / "full_out"),
            "--fit-blocks",
            "1-3",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    report = json.loads((root / "cli" / "r.ptdf_fit.json").read_text("utf-8"))
    assert report["blocks"] == [1, 2, 3]
    assert report["regularization_mw_per_decade"] == pytest.approx(30.0)

    shifted = root / "cli" / "s.json"
    rc = _run_main(
        [
            "loop-shifts",
            str(root / "ring.json"),
            str(out),
            "--busmap",
            str(root / "cli" / "r.busmap.csv"),
            "--solution",
            str(root / "full_out"),
            "-o",
            str(shifted),
            "--damping",
            "0.5",
        ]
    )
    assert rc == 0
    assert str(shifted) in capsys.readouterr().out
    rep = json.loads((root / "cli" / "s.loopshift.json").read_text("utf-8"))
    assert rep["damping"] == pytest.approx(0.5)
    assert (root / "cli" / "Line" / "phase_shift_deg_loopshift.parquet").exists()


def test_cascade_run_loop_shift_iterations(
    ring: tuple[Case, Path], monkeypatch: pytest.MonkeyPatch
) -> None:
    _, root = ring
    commands: list[list[str]] = []

    def fake_run(cmd: list[str], check: bool) -> None:
        assert check
        commands.append(cmd)
        _write_solution(Path(cmd[cmd.index("--output-directory") + 1]))

    monkeypatch.setattr(_cascade_run.subprocess, "run", fake_run)
    monkeypatch.setattr(
        "gtopt_reduce_network._project_dispatch.project_results",
        lambda *a, **k: None,
    )
    fake_bin = root / "gtopt"
    fake_bin.write_text("", encoding="utf-8")
    with pytest.raises(ValueError, match="loop_shift_iterations"):
        _cascade_run.cascade_run(
            root / "ring.json",
            target_buses=3,
            output_dir=root / "x",
            gtopt_bin=fake_bin,
            loop_shift_iterations=-1,
        )
    paths = _cascade_run.cascade_run(
        root / "ring.json",
        target_buses=3,
        output_dir=root / "casc",
        gtopt_bin=fake_bin,
        loop_shift_iterations=2,
        loop_shift_damping=0.5,
    )
    # one reduced solve + one per iteration
    assert len(commands) == 3
    assert (root / "casc" / "Line" / "phase_shift_deg_loopshift.parquet").exists()
    red = json.loads(paths["reduced_case"].read_text("utf-8"))
    assert any("phase_shift_deg" in ln for ln in red["system"]["line_array"])
