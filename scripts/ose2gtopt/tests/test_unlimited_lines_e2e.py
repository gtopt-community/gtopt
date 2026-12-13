# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end (gtopt via ``GTOPT_BIN``): unlimited lines and equivalents.

* An OSE2000 line without an enforced limit is gtopt's unlimited line:
  ONE free signed flow column per block, no loss columns or rows.
* A reduction equivalent whose flow passes its ``loss_envelope`` prices
  that loss at the small guard, so the objective does not move with the
  ``demand_fail_cost`` (it did when the overflow tier was at the VOLL).
"""

from __future__ import annotations

import csv
import json
import os
import re
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS
from ose2gtopt.main import main
from ose2gtopt.reduction import EquivalentOptions, finish_reduction
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line
from ose2gtopt.writer import write_case

pytestmark = pytest.mark.integration


def _gtopt() -> str:
    gtopt = os.environ.get("GTOPT_BIN")
    if not gtopt or not Path(gtopt).exists():
        pytest.skip("GTOPT_BIN not set")
    return gtopt


def _run(gtopt: str, cwd: Path, *args: str) -> None:
    proc = subprocess.run(
        ["bash", "-c", 'ulimit -c unlimited; exec "$0" "$@"', gtopt, *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr


def test_unlimited_line_is_one_free_flow_column(tmp_path: Path, flat_dir: Path) -> None:
    gtopt = _gtopt()
    out = tmp_path / "mini"
    assert main(["convert", str(flat_dir), "-o", str(out)]) == 0
    plan = json.loads((out / "mini.json").read_text())
    (uid,) = [
        int(ln["uid"])
        for ln in plan["system"]["line_array"]
        if ln.get("line_losses_mode") == "none"
    ]
    _run(
        gtopt,
        out,
        "mini.json",
        "--lp-only",
        "--lp-file",
        str(tmp_path / "lp"),
        "--lp-compression",
        "none",
    )
    lp_files = sorted(tmp_path.glob("lp*.lp"))
    assert lp_files
    for lp in lp_files:
        text = lp.read_text()
        names = set(re.findall(rf"\bline_[a-z_]+_{uid}(?:_\d+)+\b", text))
        flows = {n for n in names if n.startswith(f"line_flowp_{uid}_")}
        # only the signed flow column (one per block) and the KVL angle row
        assert flows
        assert names - flows <= {
            n for n in names if n.startswith(f"line_theta_{uid}_")
        }, sorted(names - flows)
        for name in flows:  # unbounded both ways; HiGHS writes "free",
            # CPLEX "Free" (the solver writes the LP file)
            assert re.search(rf"^\s*{name}\s+free\s*$", text, re.M | re.I), name


def _two_bus_case(cost: float | None, demand_fail_cost: float) -> Any:
    """A corridor of an unlimited line (envelope 300) and a 100 MW line."""
    build = _build(
        [_bus(1, "A 220"), _bus(2, "B 220")],
        [
            _line(
                1,
                "A 220",
                "B 220",
                resistance=5.0,
                use_line_losses=True,
                loss_segments=3,
                loss_envelope=300.0,
            ),
            _line(
                2,
                "A 220",
                "B 220",
                resistance=5.0,
                tmax_ab=100.0,
                tmax_ba=100.0,
                use_line_losses=True,
                loss_segments=3,
            ),
        ],
        stages=1,
        blocks=1,
        elements={
            "generator_array": [
                {"uid": 1, "name": "g", "bus": "A 220", "pmax": 2000.0, "gcost": 10.0}
            ],
            "demand_array": [{"uid": 1, "name": "d", "bus": "B 220", "lmax": 600.0}],
        },
    )
    build.planning["options"] = {
        "model_options": {"demand_fail_cost": demand_fail_cost, "scale_objective": 1},
        "output_format": "csv",
    }
    build.planning["simulation"]["scenario_array"] = [{"uid": 1}]
    opts = EquivalentOptions(
        equivalent="corridor", corridor_capacity="sum", loss_overflow_cost=cost
    )
    finish_reduction(build, {"A 220": "A 220", "B 220": "B 220"}, opts)
    (eq,) = build.planning["system"]["line_array"]
    # 600 MW through an equivalent whose loss envelope is 400 MW
    assert "tmax_ab" not in eq and eq["loss_envelope"] == pytest.approx(400.0)
    return build


def _objective(gtopt: str, tmp_path: Path, cost: float | None, voll: float) -> float:
    out = tmp_path / f"case_{cost}_{voll}"
    write_case(_two_bus_case(cost, voll), out, "eq")
    _run(gtopt, out, "eq.json", "--solver", "highs")
    with (out / "output" / "solution.csv").open(encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert rows and all(r["status_name"].strip() == "optimal" for r in rows)
    return sum(float(r["obj_value"]) for r in rows)


def test_equivalent_overflow_loss_not_priced_at_voll(tmp_path: Path) -> None:
    gtopt = _gtopt()
    low = _objective(gtopt, tmp_path, LOSS_OVERFLOW_EPS, 300.0)
    high = _objective(gtopt, tmp_path, LOSS_OVERFLOW_EPS, 3000.0)
    # no unserved demand: the objective does not depend on the VOLL
    assert low == pytest.approx(high, rel=1e-9)
    # 'gtopt' (gtopt's default = the VOLL): the overflow loss moves with it
    old_low = _objective(gtopt, tmp_path, None, 300.0)
    old_high = _objective(gtopt, tmp_path, None, 3000.0)
    assert old_high > old_low > low
