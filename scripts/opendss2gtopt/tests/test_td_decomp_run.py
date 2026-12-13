# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the T&D Benders loop (:mod:`opendss2gtopt.td_decomp_run`).

No gtopt: the solves are replaced by a one-block toy with an analytic
value function (master ``U(P) = 10 P``, subproblem
``V(P) = 100 max(5 - P, 0) + max(P - 5, 0)``, optimum ``P = 5``, cost
50) or by fake solution objects that answer the result reads.
"""

from __future__ import annotations

import json
import os
import stat
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import td_decomp as td
from opendss2gtopt import td_decomp_run as tr

CASE = Path(__file__).resolve().parents[3] / "cases" / "itdep36_c1" / "itdep36_c1.json"
GRID = [k / 100.0 for k in range(-2000, 2001)]


def v_toy(p: float) -> float:
    return 100.0 * max(5.0 - p, 0.0) + max(p - 5.0, 0.0)


def v_slope(p: float) -> float:
    return -100.0 if p < 5.0 else 1.0


def _toy_split(candidates: list[td.Candidate] | None = None) -> td.Split:
    sub = td.Sub(
        name="h",
        ports=[td.Port("b")],
        planning={
            "system": {
                "bus_array": [{"uid": 1, "name": "d1"}],
                "line_array": [
                    {"name": "f", "bus_a": "b", "bus_b": "d1"},
                    {
                        "name": "a",
                        "bus_a": "b",
                        "bus_b": "d1",
                        "expcap": 1.0,
                        "annual_capcost": 5.0,
                    },
                ],
            }
        },
        candidates=candidates or [],
        buses=["d1"],
    )
    return td.Split(
        master={}, subs=[sub], nblocks=1, weights=[1.0], groups=[[0]], years=1.0
    )


def _fake_master(sp: td.Split, opt: td.TdOptions, cuts: Any, *, box: Any = None) -> Any:
    del sp, opt
    return {"system": {}, "cuts": {k: list(v) for k, v in cuts.items()}, "box": box}


def _solve_toy(pl: Any, y: dict[str, float] | None = None) -> tr.MasterPoint:
    lo, hi = (-20.0, 20.0)
    if pl["box"]:
        (lo_l, hi_l) = pl["box"]["h/b"]
        lo, hi = lo_l[0], hi_l[0]
    cuts = pl["cuts"].get(("h", 0), [])
    cands = []
    for p in GRID:
        if not lo - 1e-9 <= p <= hi + 1e-9:
            continue
        a = max([0.0] + [c.eval({"b": [p]}, y or {}) for c in cuts])
        cands.append((10.0 * p + a, p, a))
    assert cands
    obj, pbest, abest = min(cands, key=lambda t: t[0])
    return tr.MasterPoint(
        obj=obj,
        alpha={("h", 0): abest},
        p={"h/b": [pbest]},
        y=dict(y or {}),
        lam={"b": [10.0]},
        seconds=0.0,
    )


def _fake_eval(
    sp: td.Split,
    s: td.Sub,
    g: int,
    pt: tr.MasterPoint,
    runner: Any,
    tag: str,
    **kw: Any,
) -> tr.SubEval:
    del sp, runner, tag
    p = pt.p["h/b"][0]
    if kw.get("mip"):
        return tr.SubEval(s.name, g, v_toy(p), None, 0.0, built={"a": 1.0})
    cut = td.Cut(value=v_toy(p), point={"b": [p]}, slope={"b": [v_slope(p)]})
    return tr.SubEval(s.name, g, v_toy(p), cut, 0.0)


def _fake_priced(
    sp: td.Split, s: td.Sub, prices: Any, runner: Any, tag: str, **kw: Any
) -> tuple[td.Cut, float, tr.Response]:
    del sp, s, runner, tag, kw
    lam = prices["b"][0]
    low, pstar = min((v_toy(p) + lam * p, p) for p in GRID)
    cut = td.Cut(value=low, point={"b": [0.0]}, slope={"b": [-lam]})
    return cut, low, tr.Response(p={"b": [pstar]}, y={}, value=v_toy(pstar))


@pytest.fixture(name="toy")
def _toy(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(tr, "build_master", _fake_master)
    monkeypatch.setattr(tr, "read_master", lambda sp, sol: _solve_toy(sol))
    monkeypatch.setattr(tr, "eval_sub", _fake_eval)
    monkeypatch.setattr(tr, "priced_cut", _fake_priced)
    monkeypatch.setattr(tr, "size_of", lambda pl: {"user_constraints": 0})


def _mrunner(pl: Any, name: str, mip: bool) -> Any:
    del name, mip
    return pl


@pytest.mark.parametrize("trust", [True, False])
@pytest.mark.parametrize("price_cuts", [True, False])
def test_benders_toy_converges(toy: None, trust: bool, price_cuts: bool) -> None:
    del toy
    sp = _toy_split()
    alg = tr.Algo(tol=1e-9, trust=trust, price_cuts=price_cuts, seed_prices=(10.0,))
    res, inc, cuts = tr.benders(sp, td.TdOptions(), alg, None, _mrunner)  # type: ignore[arg-type]
    assert res.ub == pytest.approx(50.0)
    assert res.lb == pytest.approx(50.0)
    assert inc.p["h/b"][0] == pytest.approx(5.0)
    assert cuts[("h", 0)]
    assert res.history[-1]["gap"] <= 1e-9
    assert res.solves > 0


def test_benders_trust_region_and_max_iter(toy: None) -> None:
    del toy
    sp = _toy_split()
    alg = tr.Algo(max_iter=2, tol=0.0, trust_frac=0.01, price_cuts=False)
    res, _, _ = tr.benders(sp, td.TdOptions(), alg, None, _mrunner)  # type: ignore[arg-type]
    assert res.iterations == 2
    assert len(res.history) == 2


def test_box_helpers() -> None:
    pt = tr.MasterPoint(
        obj=0.0, alpha={}, p={"h/b": [10.0, 0.0]}, y={}, lam={}, seconds=0.0
    )
    box = tr._box(_toy_split(), pt, 0.5)  # pylint: disable=protected-access
    lo, hi = box["h/b"]
    assert lo == [5.0, -0.25] and hi == [15.0, 0.25]
    assert tr._inside(pt, box)  # pylint: disable=protected-access
    assert not tr._binding(pt, box)  # pylint: disable=protected-access
    pt.p["h/b"][0] = 15.0
    assert tr._binding(pt, box)  # pylint: disable=protected-access
    pt.p["h/b"][0] = 16.0
    assert not tr._inside(pt, box)  # pylint: disable=protected-access


def test_seed_prices() -> None:
    sp = _toy_split()
    sp.master = {"system": {"generator_array": [{"gcost": 30.0}, {"gcost": 0.0}]}}
    assert tr._seed_prices(sp, None) == [30.0]  # pylint: disable=protected-access
    assert tr._seed_prices(sp, (1.0, 2.0)) == [1.0, 2.0]  # pylint: disable=protected-access
    sp.master = {"system": {}}
    assert tr._seed_prices(sp, None) == [0.0]  # pylint: disable=protected-access


def test_benders_nogood_and_strengthened(
    monkeypatch: pytest.MonkeyPatch, toy: None
) -> None:
    del toy
    cand = td.Candidate("line", "a", 1.0, 1.0, True, 5.0)
    sp = _toy_split([cand])
    calls = {"n": 0}

    def read(sp_: td.Split, sol: Any) -> tr.MasterPoint:
        del sp_
        calls["n"] += 1
        # first master: an infeasible plan (x = 1), then x = 0
        nog = len(sol["system"].get("user_constraint_array", []))
        return _solve_toy(sol, {cand.dv: 1.0 if calls["n"] == 1 and not nog else 0.0})

    def ev(sp_: td.Split, s: td.Sub, g: int, pt: tr.MasterPoint, *a: Any, **kw: Any):
        if pt.y.get(cand.dv) == 1.0:
            return tr.SubEval(s.name, g, float("inf"), None, 0.0, feasible=False)
        return _fake_eval(sp_, s, g, pt, *a, **kw)

    monkeypatch.setattr(tr, "read_master", read)
    monkeypatch.setattr(tr, "eval_sub", ev)
    alg = tr.Algo(tol=1e-9, integer_cuts="strengthened", seed_prices=(10.0,))
    res, _, cuts = tr.benders(sp, td.TdOptions(), alg, None, _mrunner)  # type: ignore[arg-type]
    assert res.history[0]["nogoods"] == 1
    assert res.ub == pytest.approx(50.0)
    assert len(cuts[("h", 0)]) >= 3


@dataclass
class FakeSol:
    """Answers the result reads of :mod:`td_decomp_run`."""

    planning: dict[str, Any]
    obj: float = 7.0
    seconds: float = 0.1
    blocks: dict[tuple[str, str, int], list[float]] = field(default_factory=dict)
    firsts: dict[tuple[str, str, int], float] = field(default_factory=dict)

    def block(self, cls: str, fld: str, uid: int) -> list[float]:
        nb = len(self.planning["simulation"]["block_array"])
        return self.blocks.get((cls, fld, uid), [1.0] * nb)

    def first(self, cls: str, fld: str, uid: int) -> float:
        return self.firsts.get((cls, fld, uid), 2.0)


def _planning() -> dict[str, Any]:
    return json.loads(CASE.read_text(encoding="utf-8"))


def test_read_master_and_eval_sub_with_fake_solutions() -> None:
    pl = _planning()
    opt = td.TdOptions(d_invest="master")
    sp = td.split(pl, opt)
    mpl = td.build_master(sp, opt, {})
    pt = tr.read_master(sp, FakeSol(mpl))  # type: ignore[arg-type]
    assert pt.p["h_n4/n4"] == [0.0] * 12  # import 1 - export 1
    assert pt.lam["n4"] == [1.0] * 12
    assert pt.alpha[("h_n4", 0)] == 2.0
    assert pt.y[sp.subs[0].candidates[0].dv] == 2.0
    assert pt.upstream == pytest.approx(7.0 - 4.0)
    assert pt.built  # capainst 2.0 of every candidate
    # radial plan: build exactly one feeder to each new node
    s4 = sp.subs[0]
    names = {"d44_48_n", "d411_415_n"}
    pt.y = {c.dv: (1.0 if c.name in names else 0.0) for c in s4.candidates}
    pt.p["h_n4/n4"] = [3.0] * 12
    seen: dict[str, Any] = {}

    def run(planning: dict[str, Any], tag: str, mip: bool) -> FakeSol:
        seen["pl"], seen["tag"], seen["mip"] = planning, tag, mip
        return FakeSol(planning, obj=1000.0)

    ev = tr.eval_sub(sp, s4, 0, pt, run, "x")  # type: ignore[arg-type]
    assert ev.feasible and ev.value == 1000.0 and ev.cut is not None
    assert ev.cut.slope["n4"][0] == pytest.approx(-sp.weights[0])
    assert ev.cut.rslope[s4.candidates[0].dv] == pytest.approx(
        2.0 * s4.candidates[0].expcap
    )
    assert ev.built  # capainst read back
    ev_mip = tr.eval_sub(sp, s4, 0, pt, run, "x", mip=True)  # type: ignore[arg-type]
    assert ev_mip.cut is None
    # a non-radial plan is refused without a solve
    pt.y = {c.dv: 0.0 for c in s4.candidates}
    bad = tr.eval_sub(sp, s4, 0, pt, run, "y")  # type: ignore[arg-type]
    assert not bad.feasible
    # priced cut with pinned candidates: slopes in P and x
    xh = {c.dv: 1.0 for c in s4.candidates}
    cut, low, resp = tr.priced_cut(
        sp,
        s4,
        {"n4": [20.0] * 12},
        run,
        "p",
        mip=False,
        x_hat=xh,  # type: ignore[arg-type]
    )
    assert low == 1000.0
    assert cut.slope["n4"][0] == pytest.approx(-20.0 * sp.weights[0])
    assert cut.rslope[s4.candidates[0].dv] != 0.0
    assert resp.p["n4"] == [0.0] * 12  # import 1 - export 1
    assert resp.value == pytest.approx(1000.0)


def test_eval_sub_resources_with_fake_solutions() -> None:
    sp = td.split(_planning(), td.TdOptions())
    s4 = sp.subs[0]
    pt = tr.MasterPoint(
        obj=0.0,
        alpha={},
        p={"h_n4/n4": [-1.0] * 12},
        y={"B_h_n4_budget": 50.0},
        lam={},
        seconds=0.0,
    )
    ev = tr.eval_sub(
        sp,
        s4,
        0,
        pt,
        lambda p, t, m: FakeSol(p),
        "z",  # type: ignore[arg-type,misc]
    )
    assert ev.cut is not None
    assert ev.cut.rslope["B_h_n4_budget"] == 2.0
    assert ev.cut.point["n4"][0] == -1.0
    with pytest.raises(KeyError):
        tr._uc_dual(FakeSol(s4.planning), "nope")  # type: ignore[arg-type]  # pylint: disable=protected-access


def test_fix_plan_and_row_spend() -> None:
    opt = td.TdOptions()
    sp = td.split(_planning(), opt)
    plan = {"h_n4": {"d44_48_n": 11.7}, "h_n5": {}}
    fsp = tr.fix_plan(sp, opt, plan)
    s4 = fsp.subs[0]
    assert not s4.resources
    names = [u["name"] for u in s4.planning["system"]["user_constraint_array"]]
    assert "budget" not in names and "pin_line_d44_48_n" in names
    dv = next(
        d
        for d in fsp.master["system"]["decision_variable_array"]
        if d["name"] == "B_h_n4_budget"
    )
    assert dv["lower_bound"] == dv["upper_bound"] == pytest.approx(447.6923077 * 11.7)
    with pytest.raises(ValueError, match="budget share"):
        tr._row_spend("nonsense", {})  # pylint: disable=protected-access


def test_relax() -> None:
    pl = tr.relax(_planning())
    assert not any(ln.get("integer_expmod") for ln in pl["system"]["line_array"])


def test_lagrangian_bound(monkeypatch: pytest.MonkeyPatch) -> None:
    opt = td.TdOptions(d_invest="master")
    sp = td.split(_planning(), opt)
    pt = tr.MasterPoint(
        obj=0.0,
        alpha={},
        p={},
        y={},
        lam={"n4": [3.0] * 12, "n5": [4.0] * 12},
        seconds=0.0,
    )
    monkeypatch.setattr(
        tr,
        "priced_cut",
        lambda *a, **k: (td.Cut(1.0, {}, {}), 10.0, tr.Response({}, {}, 0.0)),
    )
    seen: dict[str, Any] = {}

    def mrun(pl: dict[str, Any], tag: str, mip: bool) -> FakeSol:
        seen["pl"] = pl
        return FakeSol(pl, obj=5.0)

    assert tr.lagrangian_bound(sp, opt, pt, None, mrun) == 25.0  # type: ignore[arg-type]
    imp = next(
        d for d in seen["pl"]["system"]["demand_array"] if d["name"] == "td_imp_h_n4_n4"
    )
    assert imp["sink_price"] == [[3.0] * 12]
    sp2 = td.split(_planning(), td.TdOptions())
    assert tr.lagrangian_bound(sp2, opt, pt, None, mrun) is None  # type: ignore[arg-type]


def _fake_result(ub: float = 10.0, lb: float = 9.0) -> tr.TdResult:
    return tr.TdResult(
        lb=lb,
        ub=ub,
        gap=(ub - lb) / ub,
        iterations=1,
        history=[],
        plan_t={},
        plan_d={},
        seconds=0.0,
        master_size={},
    )


def test_decompose_final_mip(monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[bool] = []

    def fake_benders(sp: Any, opt: Any, alg: Any, r: Any, m: Any, **kw: Any):
        calls.append(kw.get("fixed_plan", False))
        res = _fake_result(ub=12.0 if kw.get("fixed_plan") else 10.0)
        pt = tr.MasterPoint(
            0.0,
            {},
            {"h_n4/n4": [0.0] * 12, "h_n5/n5": [0.0] * 12},
            {"B_h_n4_budget": 1.0, "B_h_n5_budget": 1.0},
            {},
            0.0,
        )
        return res, pt, {}

    monkeypatch.setattr(tr, "benders", fake_benders)
    monkeypatch.setattr(
        tr,
        "eval_sub",
        lambda *a, **k: tr.SubEval("s", 0, 1.0, None, 0.0, built={"d44_48_n": 11.7}),
    )
    monkeypatch.setattr(tr, "lagrangian_bound", lambda *a: 8.5)
    r = tr.Runner(binary="x", workdir=Path("."))
    alg = tr.Algo(lagrangian=True)
    res = tr.decompose(_planning(), td.TdOptions(), alg, r, r)
    assert calls == [False, True]
    assert res.lp_bound == 9.0
    assert res.final is not None and res.ub == 12.0
    assert res.lagrangian_bound == 8.5
    assert res.plan_d["h_n4"] == {"d44_48_n": 11.7}


def _fake_gtopt(tmp_path: Path, status: str = "optimal", rc: int = 0) -> Path:
    tmp_path.mkdir(parents=True, exist_ok=True)
    exe = tmp_path / "gtopt"
    exe.write_text(
        "#!/bin/sh\n"
        'out=""\nwhile [ $# -gt 0 ]; do [ "$1" = "-d" ] && out="$2"; shift; done\n'
        'mkdir -p "$out"\n'
        f'printf "scene,phase,status,status_name,obj_value\\n0,0,0,{status},42.5\\n"'
        ' > "$out/solution.csv"\n'
        f"exit {rc}\n",
        encoding="utf-8",
    )
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    return exe


def test_runner_records_stats(tmp_path: Path) -> None:
    pl = _planning()
    r = tr.Runner(binary=str(_fake_gtopt(tmp_path)), workdir=tmp_path / "w")
    sol = r(pl, "a/b", True)
    assert sol.obj == 42.5
    assert r.stats["a/b"][0] >= 0.0
    bad = tr.Runner(binary=str(_fake_gtopt(tmp_path / "x", rc=3)), workdir=tmp_path)
    with pytest.raises(RuntimeError, match="rc 3"):
        bad(pl, "c", False)
    inf = tr.Runner(
        binary=str(_fake_gtopt(tmp_path / "x", status="infeasible")), workdir=tmp_path
    )
    with pytest.raises(RuntimeError, match="infeasible"):
        inf(pl, "d", False)


def test_main(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    pl = _planning()
    pl["options"]["input_directory"] = "data"
    case = tmp_path / "case" / "c.json"
    case.parent.mkdir()
    case.write_text(json.dumps(pl), encoding="utf-8")
    seen: dict[str, Any] = {}

    def fake_dec(planning: Any, opt: Any, alg: Any, r: Any, m: Any, **kw: Any):
        seen["opt"], seen["alg"], seen["planning"] = opt, alg, planning
        return _fake_result()

    monkeypatch.setattr(tr, "decompose", fake_dec)
    out = tmp_path / "out"
    rc = tr.main(
        [
            str(case),
            "-o",
            str(out),
            "--gtopt",
            str(_fake_gtopt(tmp_path)),
            "--lp",
            "--no-radiality",
            "--d-invest",
            "master",
            "--unsigned-head",
            "--jobs",
            "3",
        ]
    )
    assert rc == 0
    res = json.loads((out / "td_result.json").read_text(encoding="utf-8"))
    assert res["monolithic"]["obj"] == 42.5
    assert res["rel_diff_ub"] == pytest.approx((10.0 - 42.5) / 42.5)
    assert seen["opt"].d_invest == "master" and not seen["opt"].signed_head
    assert seen["alg"].jobs == 3
    assert seen["planning"]["options"]["model_options"]["ldf_radiality"] is False
    mono_case = json.loads(
        (out / "work" / "monolithic" / "case.json").read_text(encoding="utf-8")
    )
    assert os.path.isabs(mono_case["options"]["input_directory"])
