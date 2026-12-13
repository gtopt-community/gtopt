# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""T&D decomposition against the gtopt binary (skips without it).

* **Cut validity, signed head**: a subproblem pinned at ``P^`` gives the
  cut ``V^ + s.(P - P^)``; re-solving it at other head flows, imports
  and exports (``P < 0``, the spill recourse) alike, must never fall
  below the cut, and must touch it at ``P^``.
* **Pin slope**: the slope in a candidate column read from the pin row
  dual bounds the value change of a finite step of that column.
* **Small e2e**: ``itdep36_c1`` decomposed equals the monolithic solve,
  LP (no radiality) and MIP (distribution investments in the master).
* **Full itdep36** (slow, needs ``GTOPT_ITDEP36_CASE``): the decomposed
  MIP reproduces the monolithic optimum.
"""

from __future__ import annotations

import copy
import json
import os
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt import td_decomp as td
from opendss2gtopt import td_decomp_run as tr

BIN = gtopt_binary()
pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(not BIN, reason="gtopt binary not available"),
]

CASE = Path(__file__).resolve().parents[3] / "cases" / "itdep36_c1" / "itdep36_c1.json"
SOLVER = os.environ.get("GTOPT_SOLVER", "")
# the monolithic plan of itdep36_c1 (radial, within the budget)
PLAN = {
    "d4_41_r",
    "d4_49_r",
    "d44_48_n",
    "d414_415_n",
    "d5_51_r",
    "d5_59_r",
    "d59_510_r",
    "d57_58_n",
    "d511_515_n",
}


def _runner(tmp_path: Path) -> tr.Runner:
    return tr.Runner(binary=str(BIN), workdir=tmp_path, solver=SOLVER, threads=1)


def _split_master() -> td.Split:
    planning = json.loads(CASE.read_text(encoding="utf-8"))
    return td.split(planning, td.TdOptions(d_invest="master"))


def _point(sub: td.Sub, p: list[float], y: dict[str, float]) -> Any:
    return tr.MasterPoint(
        obj=0.0,
        alpha={},
        p={f"{sub.name}/{port.bus}": list(p) for port in sub.ports},
        y=dict(y),
        lam={},
        seconds=0.0,
    )


def _plan_y(sp: td.Split) -> dict[str, float]:
    return {c.dv: 1.0 if c.name in PLAN else 0.0 for s in sp.subs for c in s.candidates}


def test_cut_valid_for_imports_and_exports(tmp_path: Path) -> None:
    sp = _split_master()
    sub = next(s for s in sp.subs if s.name == "h_n4")
    run = _runner(tmp_path)
    y = _plan_y(sp)
    # a feasible import profile: the priced subproblem's response
    prices = {port.bus: [60.0] * sp.nblocks for port in sub.ports}
    _, _, resp = tr.priced_cut(
        sp,
        sub,
        prices,
        run,
        "priced",
        mip=False,
        x_hat={c.dv: y[c.dv] for c in sub.candidates},
    )
    p_hat = resp.p[sub.ports[0].bus]
    base = tr.eval_sub(sp, sub, 0, _point(sub, p_hat, y), run, "base")
    assert base.feasible and base.cut is not None
    cut = base.cut
    assert cut.eval(cut.point, cut.rpoint) == pytest.approx(base.value, rel=1e-9)
    bus = sub.ports[0].bus
    trials = {
        "up": [v * 1.05 for v in p_hat],
        "down": [v * 0.95 for v in p_hat],
        "block": [v + (0.5 if i == 3 else 0.0) for i, v in enumerate(p_hat)],
        "export": [-0.5 if i == 0 else v for i, v in enumerate(p_hat)],
    }
    for tag, p in trials.items():
        ev = tr.eval_sub(sp, sub, 0, _point(sub, p, y), run, tag)
        bound = cut.eval({bus: p}, cut.rpoint)
        # a valid cut: V(P) >= V^ + s.(P - P^), exports included
        assert ev.value >= bound - 1e-6 * max(abs(ev.value), 1.0), tag


def test_pin_slope_bounds_a_step(tmp_path: Path) -> None:
    sp = _split_master()
    sub = next(s for s in sp.subs if s.name == "h_n5")
    run = _runner(tmp_path)
    y = _plan_y(sp)
    prices = {port.bus: [60.0] * sp.nblocks for port in sub.ports}
    xh = {c.dv: y[c.dv] for c in sub.candidates}
    _, _, resp = tr.priced_cut(sp, sub, prices, run, "priced", mip=False, x_hat=xh)
    p_hat = resp.p[sub.ports[0].bus]
    base = tr.eval_sub(sp, sub, 0, _point(sub, p_hat, y), run, "base")
    assert base.cut is not None
    # a replacement already built, dropped: the cut bounds the new value
    cand = next(c for c in sub.candidates if c.name == "d5_51_r")
    y2 = dict(y)
    y2[cand.dv] = 0.0
    ev = tr.eval_sub(sp, sub, 0, _point(sub, p_hat, y2), run, "step", fixed_plan=False)
    if ev.feasible:
        bound = base.cut.eval(base.cut.point, {**base.cut.rpoint, cand.dv: 0.0})
        assert ev.value >= bound - 1e-6 * max(abs(ev.value), 1.0)


def _main(tmp_path: Path, *extra: str) -> dict[str, Any]:
    out = tmp_path / "out"
    argv = [str(CASE), "-o", str(out), "--gtopt", str(BIN), "--max-iter", "60"]
    if SOLVER:
        argv += ["--solver", SOLVER]
    assert tr.main([*argv, *extra]) == 0
    return json.loads((out / "td_result.json").read_text(encoding="utf-8"))


def test_c1_lp_decomposed_equals_monolithic(tmp_path: Path) -> None:
    res = _main(tmp_path, "--lp", "--no-radiality")
    mono = res["monolithic"]["obj"]
    dec = res["decomposed"]
    assert dec["ub"] == pytest.approx(mono, rel=1e-6)
    assert dec["lb"] == pytest.approx(mono, rel=1e-6)
    assert dec["gap"] <= 1e-6


@pytest.mark.slow
def test_c1_mip_master_decomposed_equals_monolithic(tmp_path: Path) -> None:
    res = _main(tmp_path, "--d-invest", "master")
    mono = res["monolithic"]["obj"]
    dec = res["decomposed"]
    assert dec["ub"] == pytest.approx(mono, rel=1e-6)
    assert dec["gap"] <= 1e-6
    built = {n for plan in dec["plan_d"].values() for n in plan}
    assert built == PLAN


@pytest.mark.slow
@pytest.mark.skipif(
    not os.environ.get("GTOPT_ITDEP36_CASE"),
    reason="GTOPT_ITDEP36_CASE (opendss2gtopt-bench-itdep output) not set",
)
def test_full_itdep36_mip(tmp_path: Path) -> None:
    case = Path(os.environ["GTOPT_ITDEP36_CASE"])
    planning = json.loads(case.read_text(encoding="utf-8"))
    local = tmp_path / case.name
    local.write_text(json.dumps(copy.deepcopy(planning)), encoding="utf-8")
    out = tmp_path / "out"
    argv = [
        str(local),
        "-o",
        str(out),
        "--gtopt",
        str(BIN),
        "--d-invest",
        "master",
        "--scenario-blocks",
        "140",
        "--jobs",
        "4",
    ]
    if SOLVER:
        argv += ["--solver", SOLVER]
    assert tr.main(argv) == 0
    res = json.loads((out / "td_result.json").read_text(encoding="utf-8"))
    assert res["decomposed"]["ub"] == pytest.approx(res["monolithic"]["obj"], rel=1e-5)
