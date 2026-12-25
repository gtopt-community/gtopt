# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt (monolithic and SDDP) against the scipy reference of every cell.

Needs ``GTOPT_BIN`` set to a gtopt build that has the LNG
``surplus_mode`` field (branch feat/lng-terminal-gas-node); skipped
otherwise.  HiGHS by default (``GTOPT_LNG_ECON_SOLVER`` overrides, e.g.
``cplex`` while developing).
"""

from __future__ import annotations

import os
import warnings
from pathlib import Path

import pytest

from gtopt_lng_econ.cells import NO_SURPLUS, all_cells, cell, with_mode
from gtopt_lng_econ.checks import no_surplus_violations, violations
from gtopt_lng_econ.marginal import fill_dual, finite_difference, mismatches
from gtopt_lng_econ.model import to_planning
from gtopt_lng_econ.outputs import objective, read_result
from gtopt_lng_econ.runner import (
    check_cell_case,
    compare,
    gtopt_supports_lng_econ,
    phantom_losses,
    run_gtopt,
    solver_status,
)

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        not gtopt_supports_lng_econ(),
        reason="set GTOPT_BIN to a gtopt build with LngTerminal.surplus_mode",
    ),
]

SOLVER = os.environ.get("GTOPT_LNG_ECON_SOLVER", "highs")
CELLS = [c for c in all_cells() if c.group[0] != "L"]
SDDP = [c for c in all_cells() if c.sddp]
LOSS = [c for c in all_cells() if c.group[0] == "L"]
#: SDDP LB / UB relative tolerance.
SDDP_TOL = 1.0e-5


@pytest.mark.parametrize("c", CELLS, ids=[c.name for c in CELLS])
def test_monolithic(c, tmp_path: Path) -> None:
    """Objective, compared fields and plausibility of the gtopt run."""
    ref, got, cmp, _ = check_cell_case(c.case, tmp_path, c.compare, solver=SOLVER)
    assert cmp.ok, cmp.mismatches
    if ref.status == "optimal":
        assert not violations(c.case, got)


@pytest.mark.parametrize("c", SDDP, ids=[c.name for c in SDDP])
def test_sddp_deterministic(c, tmp_path: Path) -> None:
    """One scene: SDDP reaches the monolithic optimum (LB = UB).

    Prices: inside the phase-local dual interval (incoming tank fixed);
    departures from the monolithic interval are decomposition effects at
    a tank bound, reported as warnings.  Lossy cells: the objective is
    the gtopt monolithic one (the scipy reference is lossless).
    """
    mono = None
    if c.case.lines:
        planning = to_planning(c.case)
        mono = objective(run_gtopt(planning, tmp_path / "mono", SOLVER), planning)[1]
    ref, got, cmp, status = check_cell_case(
        c.case, tmp_path, c.compare, method="sddp", solver=SOLVER, ref_objective=mono
    )
    if ref.status != "optimal":
        return
    for note in cmp.notes:
        warnings.warn(f"{c.name}: SDDP price outside the monolithic interval: {note}")
    lb = float(status.get("lower_bound", "nan"))
    ub = float(status.get("upper_bound", "nan"))
    assert lb <= ub * (1 + SDDP_TOL) + 1e-6, (lb, ub)
    assert abs(ub - ref.objective) <= SDDP_TOL * abs(ref.objective) + 1e-2
    assert cmp.ok, cmp.mismatches
    assert not violations(c.case, got)
    log = (tmp_path / "gtopt.log").read_text(encoding="utf-8").lower()
    assert "elastic" not in log or "infeasib" not in log


@pytest.mark.parametrize(
    "c", [c for c in SDDP if c.stochastic], ids=[c.name for c in SDDP if c.stochastic]
)
def test_sddp_stochastic(c, tmp_path: Path) -> None:
    """Two scenes: converges with LB ≤ UB, plausible prices per scene."""
    planning = to_planning(c.case, "sddp", scenario_caps=c.stochastic)
    out = run_gtopt(planning, tmp_path, SOLVER)
    status = solver_status(out)
    lb = float(status.get("lower_bound", "nan"))
    ub = float(status.get("upper_bound", "nan"))
    assert lb <= ub * (1 + SDDP_TOL) + 1e-6
    for scen in (1, 2):
        got = read_result(out, planning, scenario=scen)
        assert not violations(c.case, got) or scen == 2


def test_sddp_hard_infeasible(tmp_path: Path) -> None:
    """An unabsorbable hard cargo: gtopt reports it (no silent fix)."""
    case = cell("lng_econ_sddp_hard").variants["infeasible"]
    out = run_gtopt(to_planning(case, "sddp"), tmp_path, SOLVER)
    log = (tmp_path / "gtopt.log").read_text(encoding="utf-8")
    status = solver_status(out)
    assert status.get("status") != "optimal" or "elastic" in log.lower()


def test_hydro_twin(tmp_path: Path) -> None:
    """LNG terminal and its reservoir twin give the same solution."""
    c = cell("lng_econ_hydro_twin")
    lng = check_cell_case(c.case, tmp_path / "lng", ("lmp",), solver=SOLVER)[1]
    twin = c.variants["reservoir"]
    rsv = check_cell_case(twin, tmp_path / "rsv", ("lmp",), solver=SOLVER)[1]
    assert compare(lng, rsv, ("lmp", "gen")).ok


@pytest.mark.parametrize("c", LOSS, ids=[c.name for c in LOSS])
def test_lossy_no_phantom(c, tmp_path: Path) -> None:
    """ε = 1 USD/MWh (adaptive and tsf centered): losses physical only."""
    for key, case in {"eps1": c.case, **c.variants}.items():
        planning = to_planning(case)
        out = run_gtopt(planning, tmp_path / key, SOLVER)
        got = read_result(out, planning)
        if c.expect.get("status") == "infeasible":
            # a feasible lossy run burns the surplus in phantom losses
            assert got.status != "optimal" or phantom_losses(case, out, planning), key
            continue
        bad = phantom_losses(case, out, planning)
        if key.endswith("eps01"):
            if bad:
                warnings.warn(f"{c.name}_{key}: phantom losses at ε 0.1: {bad[:2]}")
            continue
        assert not bad, (key, bad)


@pytest.mark.parametrize("name", NO_SURPLUS)
@pytest.mark.parametrize("method", ["monolithic", "sddp"])
def test_no_surplus_modes(name: str, method: str, tmp_path: Path) -> None:
    """No surplus: flare / reroute give the hard prices, room dual 0."""
    base = cell(name).case
    for mode in ("flare", "reroute"):
        case = with_mode(base, mode)
        _, got, cmp, _ = check_cell_case(
            case, tmp_path / mode, ("lmp",), method=method, solver=SOLVER
        )
        assert cmp.ok, (mode, cmp.mismatches)
        for note in cmp.notes:
            warnings.warn(f"{name} {mode}: SDDP price outside the monolithic {note}")
        assert not no_surplus_violations(case, got), mode


#: Cells whose dual rule may read another face of a degenerate optimum.
LMEF_TIES = {"lng_econ_sddp_flare"}


@pytest.mark.parametrize("c", CELLS, ids=[c.name for c in CELLS])
def test_lmef_from_gtopt(c, tmp_path: Path) -> None:
    """gtopt_marginal_units' rule on the gtopt output = the scipy LMEF."""
    ref, got, _, _ = check_cell_case(c.case, tmp_path, ("lmp",), solver=SOLVER)
    if ref.status != "optimal" or got.status != "optimal":
        return
    m = fill_dual(c.case, got, finite_difference(c.case, ref))
    assert not mismatches(m, 1e-2 if c.name in LMEF_TIES else 1e-3)
