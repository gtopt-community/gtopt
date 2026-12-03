# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/n1_reference.py (independent N-1 reference solver)."""

from __future__ import annotations

import dataclasses
import math
import sys
from pathlib import Path

import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position
import n1_reference as ref
from n1_cases import tri3
from n1_reference import Contingency, FlowLimit, Gen, Line, Load, Network

BACKENDS = ["scipy"] + (["highspy"] if ref.HAVE_HIGHSPY else [])


def all_ctgs(net: Network) -> list[Contingency]:
    return [Contingency(f"c_{ln.name}", (ln.name,)) for ln in net.lines]


def radial() -> Network:
    """tri3 plus a radial bus b4 fed by l3_4."""
    net = tri3()
    return dataclasses.replace(
        net,
        buses=(*net.buses, "b4"),
        lines=(*net.lines, Line("l3_4", "b3", "b4", 0.2, 100.0)),
        loads=(*net.loads, Load("d4", "b4", 20.0)),
    )


def mustrun() -> Network:
    return Network(
        "mustrun2",
        ("n", "s"),
        (
            Line("c1", "n", "s", 0.05, 200.0, lte=225.0, ste=250.0),
            Line("c2", "n", "s", 0.05, 200.0, lte=225.0, ste=250.0),
        ),
        (
            Gen("g_mr", "n", 400.0, pmin=300.0, cost=10.0),
            Gen("g_s", "s", 200.0, cost=50.0),
        ),
        (Load("d_s", "s", 400.0),),
    )


# ── ratings and algebra ────────────────────────────────────────────────


def test_post_rating_fallback() -> None:
    full = Line("a", "x", "y", 0.1, 100.0, lte=110.0, ste=120.0)
    assert ref.post_rating(full, "ste") == (120.0, "ste")
    assert ref.post_rating(full, "lte") == (110.0, "lte")
    assert ref.post_rating(full, "normal") == (100.0, "normal")
    only_lte = Line("a", "x", "y", 0.1, 100.0, lte=110.0)
    assert ref.post_rating(only_lte, "ste") == (110.0, "lte")
    bare = Line("a", "x", "y", 0.1, 100.0)
    assert ref.post_rating(bare, "ste") == (100.0, "normal")
    assert ref.post_rating(bare, "lte") == (100.0, "normal")
    with pytest.raises(ValueError, match="unknown rating"):
        ref.post_rating(bare, "emergency")


def test_ptdf_triangle_hand_values() -> None:
    net = tri3()
    h = ref.ptdf(net)
    assert np.allclose(h[:, 0], 0.0)  # reference column
    transfer = h[:, 0] - h[:, 2]  # 1 MW from b1 to b3
    assert transfer == pytest.approx([1 / 3, 2 / 3, 1 / 3])
    h_out = ref.ptdf(net, ("l1_3",))
    assert np.allclose(h_out[1], 0.0)
    assert (h_out[:, 0] - h_out[:, 2]) == pytest.approx([1.0, 0.0, 1.0])


def test_lodf_triangle_and_islanding() -> None:
    dmat = ref.lodf(tri3())
    assert dmat[0, 1] == pytest.approx(1.0)  # 1-3 out: all onto 1-2
    assert np.allclose(np.diag(dmat), -1.0)
    rad = ref.lodf(radial())
    assert np.all(np.isnan(np.delete(rad[:, 3], 3)))  # l3_4 islands b4


def test_islands_and_errors() -> None:
    net = radial()
    assert ref.n_islands(net) == 1
    assert ref.n_islands(net, ("l3_4",)) == 2
    with pytest.raises(ValueError, match="islands"):
        ref.ptdf(net, ("l3_4",))
    with pytest.raises(KeyError):
        net.line("nope")
    with pytest.raises(ValueError, match="unknown lines"):
        ref.solve_ptdf(net, [Contingency("x", ("nope",))])
    with pytest.raises(ValueError, match="unknown lines"):
        ref.solve_ptdf(net, [Contingency("x", ())])


def test_lodf_matches_rebuilt_ptdf() -> None:
    net = tri3()
    res = ref.solve_ptdf(net, all_ctgs(net))
    dmat = ref.lodf(net)
    pos = {ln.name: i for i, ln in enumerate(net.lines)}
    for p in res.post:
        k = pos[p.contingency[2:]]
        m = pos[p.line]
        expected = res.flow[p.line] + dmat[m, k] * res.flow[p.contingency[2:]]
        assert p.flow == pytest.approx(expected, abs=1e-9)


# ── preventive N-1 DC-OPF ──────────────────────────────────────────────


@pytest.mark.parametrize("backend", BACKENDS)
@pytest.mark.parametrize(
    ("rating", "objective"),
    # normal: g1 <= 200 (1-3 out) and g2 <= 200 (2-3 out sends g2 over
    # 2-1-3), so 50 MW are shed at 1000 $/MWh.
    [("ste", 10500.0), ("lte", 12500.0), ("normal", 62000.0)],
)
def test_triangle_hand_objective(backend: str, rating: str, objective: float) -> None:
    net = tri3()
    base = ref.solve_ptdf(net, backend=backend)
    assert base.objective == pytest.approx(4500.0)
    res = ref.solve_ptdf(net, all_ctgs(net), rating, backend=backend)
    assert res.status == "optimal"
    assert res.objective == pytest.approx(objective)
    # Post-contingency flow on 1-2 after 1-3 trips equals g1 (LODF = 1).
    pair = next(p for p in res.post if (p.contingency, p.line) == ("c_l1_3", "l1_2"))
    assert pair.binding
    assert pair.flow == pytest.approx(res.gen["g1"])
    assert pair.rating_used == rating
    assert pair.loading == pytest.approx(1.0)
    assert abs(pair.dual) > 0
    copies = ref.solve_copies(net, all_ctgs(net), rating, backend=backend)
    assert copies.objective == pytest.approx(objective)


@pytest.mark.parametrize("backend", BACKENDS)
def test_lmp_equals_finite_difference(backend: str) -> None:
    net = tri3()
    ctgs = all_ctgs(net)
    res = ref.solve_ptdf(net, ctgs, backend=backend)
    for bus in ("b2", "b3"):
        bumped = dataclasses.replace(net, loads=(*net.loads, Load("eps", bus, 1.0)))
        diff = ref.solve_ptdf(bumped, ctgs, backend=backend).objective - res.objective
        assert res.lmp[bus] == pytest.approx(diff, abs=1e-6)


def test_duration_scales_objective_not_lmp() -> None:
    res = ref.solve_ptdf(dataclasses.replace(tri3(), duration=2.0), all_ctgs(tri3()))
    assert res.objective == pytest.approx(21000.0)
    assert res.lmp["b3"] == pytest.approx(50.0)


def test_islanding_contingency_skipped() -> None:
    net = radial()
    res = ref.solve_ptdf(net, all_ctgs(net))
    assert res.skipped == ["c_l3_4"]
    plain = ref.solve_ptdf(net, all_ctgs(net)[:3])
    assert res.objective == pytest.approx(plain.objective)
    assert ref.check_dispatch(net, res.gen, res.shed, all_ctgs(net))
    copies = ref.solve_copies(net, all_ctgs(net))
    assert copies.skipped == ["c_l3_4"]
    assert copies.objective == pytest.approx(res.objective)


def test_unmonitored_line_is_not_constrained() -> None:
    net = tri3()
    free = net.replace_lines(
        dataclasses.replace(ln, monitored=ln.name != "l1_2") for ln in net.lines
    )
    res = ref.solve_ptdf(free, all_ctgs(free))
    assert all(p.line != "l1_2" for p in res.post)
    assert res.objective < 10500.0
    copies = ref.solve_copies(free, all_ctgs(free))
    assert copies.objective == pytest.approx(res.objective)


@pytest.mark.parametrize("backend", BACKENDS)
def test_hard_infeasible_and_soft_penalty(backend: str) -> None:
    net = mustrun()
    ctgs = all_ctgs(net)
    assert ref.solve_ptdf(net, ctgs, backend=backend).status == "infeasible"
    assert ref.solve_copies(net, ctgs, backend=backend).status == "infeasible"
    soft = ref.solve_ptdf(net, ctgs, penalty=100.0, backend=backend)
    assert soft.objective == pytest.approx(18000.0)
    assert soft.gen["g_mr"] == pytest.approx(300.0)
    assert soft.penalty_cost == pytest.approx(10000.0)
    assert sorted(p.violation for p in soft.post) == pytest.approx([50.0, 50.0])
    cheap = ref.solve_ptdf(net, ctgs, penalty=10.0, backend=backend)
    assert cheap.objective == pytest.approx(7000.0)
    assert cheap.gen["g_mr"] == pytest.approx(400.0)


def test_exogenous_flow_limits() -> None:
    net = tri3()
    upper = FlowLimit("sd", (("l1_2", 1.0), ("l1_3", 1.0)), hi=300.0)
    res = ref.solve_ptdf(net, limits=[upper])
    assert res.flow["l1_2"] + res.flow["l1_3"] == pytest.approx(300.0)
    lower = FlowLimit("floor", (("l2_3", 1.0),), lo=200.0)
    res2 = ref.solve_ptdf(net, limits=[lower])
    assert res2.flow["l2_3"] == pytest.approx(200.0)
    assert any(abs(v) > 0 for v in res2.lmp.values())


def test_unique_flags_detect_ties() -> None:
    res = ref.solve_ptdf(tri3(), unique=True)
    assert res.unique["gen:g1"] and res.unique["flow:l1_3"]
    tie = dataclasses.replace(
        tri3(),
        gens=(Gen("g1", "b1", 600.0, cost=10.0), Gen("g1b", "b1", 600.0, cost=10.0)),
    )
    res2 = ref.solve_ptdf(tie, unique=True)
    assert not res2.unique["gen:g1"]
    assert res2.unique["flow:l1_3"]
    assert res2.unique["shed:d3"]


def test_check_dispatch_reports_violation() -> None:
    net = tri3()
    base = ref.solve_ptdf(net)
    post = ref.check_dispatch(net, base.gen, base.shed, all_ctgs(net), "ste")
    worst = max(post, key=lambda p: p.violation)
    assert (worst.contingency, worst.line) == ("c_l1_3", "l1_2")
    assert worst.violation == pytest.approx(450.0 - 300.0)


def test_postflow_loading_zero_limit() -> None:
    assert math.isinf(ref.PostFlow("c", "l", 1.0, 0.0, "normal").loading)


# ── angle copies, redispatch and TEP ───────────────────────────────────


def corridor_tep() -> Network:
    return Network(
        "sc",
        ("n", "m", "s"),
        (
            Line("e1", "n", "s", 0.04, 1000.0, ste=1100.0),
            Line("c2", "n", "s", 0.04, 1000.0, ste=1100.0, candidate=True, cost=50.0e6),
            Line("w1", "n", "m", 0.3, 120.0, ste=140.0),
            Line("w2", "m", "s", 0.3, 120.0, ste=140.0),
        ),
        (Gen("g_n", "n", 1500.0, cost=20.0), Gen("g_s", "s", 1000.0, cost=90.0)),
        (Load("d_s", "s", 900.0),),
        duration=8760.0,
    )


@pytest.mark.parametrize("backend", BACKENDS)
def test_second_circuit_built_only_for_n1(backend: str) -> None:
    net = corridor_tep()
    base = ref.solve_copies(net, backend=backend)
    assert base.built == {"c2": 0}
    assert base.objective == pytest.approx(900 * 20 * 8760)
    ctgs = all_ctgs(net)
    res = ref.solve_copies(net, ctgs, backend=backend)
    assert res.built == {"c2": 1}
    assert res.objective == pytest.approx(900 * 20 * 8760 + 50.0e6)
    assert not res.skipped
    built = ref.build(net, res.built)
    assert [ln.name for ln in built.lines] == ["e1", "c2", "w1", "w2"]
    assert not any(ln.candidate for ln in built.lines)
    assert ref.build(net, base.built).lines[1].name == "w1"
    names = {(p.contingency, p.line) for p in res.post}
    assert ("c_e1", "c2") in names


def test_redispatch_never_costs_more() -> None:
    net = tri3()
    ctgs = all_ctgs(net)
    prev = ref.solve_copies(net, ctgs, "normal")
    corr = ref.solve_copies(net, ctgs, "normal", redispatch=True)
    assert corr.objective <= prev.objective + 1e-6
    assert corr.objective == pytest.approx(4500.0)


def test_big_m_span_is_sum_of_corridors() -> None:
    net = corridor_tep()
    # n-s corridor counted once (0.04 * 1100), w1 and w2 (0.3 * 140).
    assert ref.big_m_span(net, "ste") == pytest.approx(0.04 * 1100 + 2 * 0.3 * 140)


def test_tep_islanding_state_is_infeasible_not_skipped() -> None:
    net = Network(
        "radial_gen",
        ("a", "b"),
        (Line("c1", "a", "b", 0.1, 100.0, candidate=True, cost=1.0),),
        (Gen("g", "a", 50.0, pmin=50.0),),
        (Load("d", "b", 50.0),),
    )
    res = ref.solve_copies(net, [Contingency("x", ("c1",))])
    assert res.status == "infeasible"


# ── backends ───────────────────────────────────────────────────────────


def test_backend_selection(monkeypatch: pytest.MonkeyPatch) -> None:
    model = ref.Model()
    x = model.var(0.0, 10.0, 1.0)
    model.row({x: 1.0}, 2.0, ref.INF)
    with pytest.raises(ValueError, match="unknown backend"):
        ref.solve_model(model, "gurobi")
    monkeypatch.setattr(ref, "HAVE_HIGHSPY", False)
    with pytest.raises(RuntimeError, match="highspy"):
        ref.solve_model(model, "highspy")
    sol = ref.solve_model(model, "auto")
    assert sol.objective == pytest.approx(2.0)
    assert sol.row_dual is not None and sol.row_dual[0] == pytest.approx(1.0)


@pytest.mark.parametrize("backend", BACKENDS)
def test_infeasible_mip_and_ranged_rows(backend: str) -> None:
    model = ref.Model()
    y = model.var(0.0, 1.0, 1.0, integer=True)
    model.row({y: 2.0}, 1.0, 1.0)  # 2y = 1 has no integer solution
    assert ref.solve_model(model, backend).status == "infeasible"
    lp = ref.Model()
    x = lp.var(-ref.INF, ref.INF, 1.0)
    lp.row({x: 1.0}, 3.0, 5.0)  # ranged row, lower side active
    sol = ref.solve_model(lp, backend)
    assert sol.objective == pytest.approx(3.0)
    assert sol.row_dual is not None and sol.row_dual[0] == pytest.approx(1.0)


def test_pandapower_post_flows_agree() -> None:
    pytest.importorskip("pandapower")
    net = tri3()
    ctgs = all_ctgs(net)
    res = ref.solve_ptdf(net, ctgs)
    flows = ref.pandapower_post_flows(net, res.gen, res.shed, ctgs)
    for name, flow in res.flow.items():
        assert flows[("", name)] == pytest.approx(flow, abs=1e-6)
    for p in res.post:
        assert flows[(p.contingency, p.line)] == pytest.approx(p.flow, abs=1e-6)
    rad = radial()
    rres = ref.solve_ptdf(rad, all_ctgs(rad))
    rflows = ref.pandapower_post_flows(rad, rres.gen, rres.shed, all_ctgs(rad))
    assert not any(c == "c_l3_4" for c, _l in rflows)


def test_drop_dead_islands() -> None:
    net = ref.Network(
        "dead",
        ("a", "b", "c", "d", "e"),
        (
            ref.Line("ab", "a", "b", 0.1, 100.0),
            ref.Line("cd", "c", "d", 0.1, 100.0),
        ),
        (ref.Gen("g", "a", 100.0), ref.Gen("idle", "c", 50.0)),
        (ref.Load("l", "b", 50.0),),
    )
    live = ref.drop_dead_islands(net)
    assert live.buses == ("a", "b")
    assert [ln.name for ln in live.lines] == ["ab"]
    assert ref.drop_dead_islands(live) is live
    assert ref.n_islands(live) == 1
    assert [g.name for g in live.gens] == ["g"]
    must = dataclasses.replace(
        net, gens=(ref.Gen("g", "a", 100.0), ref.Gen("mr", "c", 50.0, pmin=10.0))
    )
    assert ref.drop_dead_islands(must).buses == ("a", "b", "c", "d")


def test_cplex_backend(monkeypatch: pytest.MonkeyPatch, tmp_path) -> None:
    """MILPs go to the CPLEX interactive optimizer via MPS; LPs stay on
    HiGHS.  A fake ``cplex`` writes the XML solution CPLEX would."""
    pytest.importorskip("highspy")
    fake = tmp_path / "cplex"
    fake.write_text(
        "#!/bin/sh\n"
        'for a in "$@"; do case "$a" in "write "*) f="${a#write }";; esac; done\n'
        "cat > \"$f\" <<'X'\n"
        '<?xml version="1.0"?><CPLEXSolution><header objectiveValue="2"'
        ' solutionStatusString="integer optimal solution"/><variables>'
        '<variable name="c0" index="0" value="1"/>'
        '<variable name="c1" index="1" value="0"/></variables></CPLEXSolution>\n'
        "X\n",
        encoding="utf-8",
    )
    fake.chmod(0o755)
    monkeypatch.setenv("N1_CPLEX_BIN", str(fake))
    m = ref.Model()
    a = m.var(0.0, 1.0, 2.0, integer=True)
    b = m.var(0.0, 1.0, 3.0, integer=True)
    m.row({a: 1.0, b: 1.0}, 1.0, ref.INF)
    sol = ref.solve_model(m, "cplex")
    assert sol.status == "optimal" and sol.objective == pytest.approx(2.0)
    assert list(sol.x) == [1.0, 0.0]
    fake.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    assert ref.solve_model(m, "cplex").status == "infeasible"
    fake.write_text(
        "#!/bin/sh\n"
        'for a in "$@"; do case "$a" in "write "*) f="${a#write }";; esac; done\n'
        'echo \'<CPLEXSolution><header solutionStatusString="integer infeasible"/>'
        '</CPLEXSolution>\' > "$f"\n',
        encoding="utf-8",
    )
    assert ref.solve_model(m, "cplex").status == "infeasible"
    lp = ref.Model()
    c = lp.var(0.0, 5.0, 1.0)
    lp.row({c: 1.0}, 2.0, ref.INF)
    assert ref.solve_model(lp, "cplex").objective == pytest.approx(2.0)
    monkeypatch.setattr(ref, "HAVE_HIGHSPY", False)
    with pytest.raises(RuntimeError, match="highspy"):
        ref.solve_model(m, "cplex")


def test_shortest_path_big_m_same_optimum() -> None:
    """The per-state shortest-path big-M gives the same Garver optima."""
    case = nc_case_garver()
    for v in case.variants:
        if v.mode == "off" and not v.redispatch:
            continue
        ctgs = v.contingencies if v.mode != "off" else ()
        a = ref.solve_copies(v.net, ctgs, v.rating, redispatch=v.redispatch)
        b = ref.solve_copies(
            v.net, ctgs, v.rating, redispatch=v.redispatch, big_m="shortest_path"
        )
        assert b.objective == pytest.approx(a.objective), v.key
    paths = ref.big_m_paths(case.variants[0].net, (), True, "normal")
    assert paths and all(m > 0 for m in paths.values())
    with pytest.raises(ValueError, match="big_m"):
        ref.solve_copies(case.variants[0].net, big_m="huge")
    assert not ref.big_m_paths(tri3(), (), True, "ste")


def nc_case_garver():
    # pylint: disable=import-outside-toplevel
    from n1_cases import case_tep_garver

    return case_tep_garver()
