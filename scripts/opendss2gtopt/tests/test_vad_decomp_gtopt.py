# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Decomposed VAD study against the gtopt binary (skips without it).

The finite-difference test checks the signs and units of the head
duals the cuts are built from: on a capped small feeder (head energy
free, so the objective is the feeder value V), raising the cap of one
block by dP must move V by ``slope_t * dP`` and raising the head set
point by dv must move V by ``sum_t wslope_t * 2 v dv`` (``w = v^2``).
"""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt import vad_decomp as vd
from opendss2gtopt import vad_decomp_run as vr
from opendss2gtopt.dss_parser import DssParser
from opendss2gtopt.feeders import synthetic_feeder_dss
from opendss2gtopt.network import build_network

BIN = gtopt_binary()
pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(not BIN, reason="gtopt binary not available"),
]


def _runner(tmp_path: Path) -> vr.GtoptRunner:
    return vr.GtoptRunner(
        binary=str(BIN),
        workdir=tmp_path,
        # GTOPT_SOLVER, else gtopt's own pick (cplex > highs > ...).
        solver=os.environ.get("GTOPT_SOLVER", ""),
        threads=1,
    )


def _case(opt: vd.DecompOptions, n: int = 14) -> vd.FeederCase:
    net = build_network(DssParser().parse_text(synthetic_feeder_dss(n, seed=3)))
    return vd.build_feeder_case(vd.FeederSpec("fd", net, "residential"), opt)


def test_head_duals_finite_difference(tmp_path: Path) -> None:
    opt = vd.DecompOptions(bess_usd_kwh=1e6)  # no BESS: a smooth V
    fc = _case(opt)
    run = _runner(tmp_path)
    priced = vr.read_feeder(fc, run(vd.set_priced(fc, opt.price()), "priced", False))
    t = max(range(24), key=lambda i: priced.p[i])
    cap = [0.97 * v for v in priced.p]  # binding cap: deficit in every block
    base = vr.read_feeder(fc, run(vd.set_capped(fc, cap), "base", False))
    dp = 1e-3 * cap[t]
    cap2 = list(cap)
    cap2[t] += dp
    up = vr.read_feeder(fc, run(vd.set_capped(fc, cap2), "dp", False))
    fd_p = (up.cost - base.cost) / dp
    assert base.slope[t] < 0.0
    assert fd_p == pytest.approx(base.slope[t], rel=2e-2)
    # the cut at the base point is a valid lower bound at the moved point
    cut = base.cut()
    lower = cut.value + sum(s * (a - b) for s, a, b in zip(cut.slope, cap2, cut.p))
    assert up.cost >= lower - 1e-6 * abs(base.cost)


def test_decomposition_matches_monolithic(tmp_path: Path) -> None:
    opt = vd.DecompOptions(bess_usd_kwh=1e6)
    net = build_network(DssParser().parse_text(synthetic_feeder_dss(12, seed=1)))
    cases = [
        vd.build_feeder_case(vd.FeederSpec("a", net, "residential"), opt),
        _case(opt, 10),
    ]
    res = vr.run_study(
        cases,
        opt,
        _runner(tmp_path),
        methods=["monolithic", "two-pass", "benders"],
        mip=False,
        max_iter=8,
    )
    mono, tp, bd = res[0], res[1], res[2]
    # same model up to the LP tolerances: two-pass is (near) exact here
    assert tp.total >= mono.total * (1.0 - 1e-4)
    assert tp.total == pytest.approx(mono.total, rel=5e-3)
    assert bd.total <= tp.total + 1e-6 * tp.total
    assert bd.lower_bound is not None
    assert bd.lower_bound <= bd.total + 1e-6 * bd.total


def test_head_voltage_dual_finite_difference(tmp_path: Path) -> None:
    """dObj/dv = sum_t wslope_t * 2 v (priced head, binding voltage band)."""
    opt = vd.DecompOptions(bess_usd_kwh=1e6, band=0.03, growth=1.0)
    fc = _case(opt)
    run = _runner(tmp_path)
    v0, dv = opt.head_pu + 1.5e-3, 5e-4  # above vmax at the head: mu_w > 0
    res = []
    for k, v in enumerate((v0, v0 + dv)):
        pl = vd.set_priced(fc, opt.price())
        vd.set_head_voltage(pl, v)
        res.append(vr.read_feeder(fc, run(pl, f"v{k}", False)))
    fd = (res[1].obj - res[0].obj) / dv
    pred = sum(res[0].wslope) * 2.0 * (v0 + 0.5 * dv)
    print(f"FD dObj/dv {fd:.6g} predicted {pred:.6g}")
    assert pred > 0.0
    assert fd == pytest.approx(pred, rel=2e-2)


@pytest.mark.parametrize(
    ("n_bus", "max_iter"),
    [
        pytest.param(6, 3, id="6bus-3it"),
        # the original size (~80 s on HiGHS, ~20 s on CPLEX): slow tier
        pytest.param(12, 6, id="12bus-6it", marks=pytest.mark.slow),
    ],
)
def test_mip_decomposition_consistent_with_monolithic(
    tmp_path: Path, n_bus: int, max_iter: int
) -> None:
    """Integer candidates: LP-relaxed feeder cuts + a final feeder MIP at
    the master's head imports give a feasible plan whose cost is no
    better than the monolithic MIP (up to the MIP gaps) and close to it."""
    opt = vd.DecompOptions(integer=True)
    net = build_network(DssParser().parse_text(synthetic_feeder_dss(n_bus, seed=1)))
    cases = [
        vd.build_feeder_case(vd.FeederSpec("a", net, "residential"), opt),
        _case(opt, 10),
    ]
    res = vr.run_study(
        cases,
        opt,
        _runner(tmp_path),
        methods=["monolithic", "two-pass", "benders"],
        mip=True,
        max_iter=max_iter,
    )
    mono, tp, bd = res[0], res[1], res[2]
    gap = 2e-3  # two MIP gaps of 1e-3
    for r in (tp, bd):
        assert r.mip
        assert r.total >= mono.total * (1.0 - gap)
        assert r.total == pytest.approx(mono.total, rel=2e-2)
    assert bd.total <= tp.total * (1.0 + gap)
