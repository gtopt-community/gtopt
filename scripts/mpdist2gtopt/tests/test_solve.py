# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt solves the reconfiguration MIP to the loss-minimum configuration.

* the synthetic ring: the configuration gtopt opens is the one with the
  smallest exact AC losses among the five radial configurations;
* ``case33bw`` (downloaded): the published optimum (7, 9, 14, 32, 37).

HiGHS (small MIPs); skips without a gtopt binary (``GTOPT_BIN``).
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from mpdist2gtopt.acflow import radial_power_flow
from mpdist2gtopt.build import build_planning
from mpdist2gtopt.main import load_benchmark
from mpdist2gtopt.matpower import parse_case
from mpdist2gtopt.run import read_solution, run_gtopt, score

pytestmark = pytest.mark.integration


def _gtopt() -> str:
    exe = gtopt_binary()
    if exe is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    return exe


def test_ring_opens_the_loss_minimum_branch(ring_m: str, tmp_path: Path) -> None:
    gtopt = _gtopt()
    case = parse_case(ring_m, "ring")
    loop = [1, 2, 3, 4, 5]
    exact = {b: radial_power_flow(case, [b]).loss_kw for b in loop}
    out, _ = run_gtopt(gtopt, build_planning(case), tmp_path, "highs")
    sol = read_solution(case, out)
    assert sol.status == "optimal"
    assert sol.opened == [min(exact, key=lambda b: exact[b])]
    # LinDistFlow books r(P^2+Q^2)/V_nom^2: a few % below the exact loss.
    assert sol.ldf_loss_kw == pytest.approx(exact[sol.opened[0]], rel=0.08)
    assert sol.ldf_loss_kw < exact[sol.opened[0]]


def test_case33bw_published_optimum(tmp_path: Path) -> None:
    gtopt = _gtopt()
    try:
        bench, case = load_benchmark("case33bw", tmp_path / "cache")
    except OSError as exc:
        pytest.skip(f"MATPOWER case not reachable: {exc}")
    out, wall = run_gtopt(gtopt, build_planning(case), tmp_path / "w", "highs")
    result = score(bench, case, read_solution(case, out, wall), "highs")
    assert result.same_as_published
    assert result.exact_loss_kw == pytest.approx(139.55, abs=0.01)
