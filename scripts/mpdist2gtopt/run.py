# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solve a reconfiguration benchmark with gtopt and score the result.

:func:`solve` writes the planning, runs gtopt, and reads back the open
switches, the LinDistFlow losses (supply minus load) and voltages, and
gtopt's own AC check (``ldf_ac_check = "report"``) when present.
:func:`score` then recomputes the chosen configuration with the exact AC
power flow and sets it next to the published optimum.
"""

from __future__ import annotations

import csv
import json
import math
import os
import subprocess
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader

from .acflow import radial_power_flow
from .cases import Benchmark, same_configuration
from .matpower import MpCase


@dataclass
class GtoptSolution:
    """What gtopt returned for one reconfiguration run."""

    status: str
    objective: float
    opened: list[int]
    supply_kw: float
    ldf_loss_kw: float
    ldf_vmin: float
    ac_loss_kw: float | None
    ac_vmin: float | None
    wall_s: float
    solve_s: float


@dataclass
class Score:
    """gtopt's configuration scored exactly, next to the published one."""

    benchmark: str
    solver: str
    opened: list[int]
    same_as_published: bool
    ldf_loss_kw: float
    ldf_vmin: float
    exact_loss_kw: float
    exact_vmin: float
    exact_vmin_bus: int
    gtopt_ac_loss_kw: float | None
    gtopt_ac_vmin: float | None
    base_exact_loss_kw: float
    published_loss_kw: float
    published_vmin: float
    published_open: list[int]
    published_exact_loss_kw: float
    wall_s: float
    solve_s: float


def _rows(path: Path) -> list[dict[str, str]]:
    if not path.is_file():
        return []
    with path.open(encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def _values(out: Path, cls: str, field_name: str) -> dict[int, float]:
    """``uid -> value`` of stream ``<cls>/<field_name>`` of @p out.

    One block, one scene and phase; read through
    :mod:`gtopt_shared.output_reader`, so every ``output_partition`` /
    format layout works.  gtopt leaves out zero values.
    """
    df = output_reader.read_stream_pandas(out, f"{cls}/{field_name}")
    if df is None:
        return {}
    return {int(u): float(v) for u, v in zip(df["uid"], df["value"], strict=True)}


def read_solution(
    case: MpCase,
    out: Path,
    wall_s: float = 0.0,
    switchable: set[int] | None = None,
) -> GtoptSolution:
    """Parse a gtopt output directory of a :func:`build_planning` run.

    ``switchable`` is the set of switchable line uids (default: every
    branch); gtopt omits zero values, so a switchable line with no
    ``switch_sol`` row is open.
    """
    sol = _rows(out / "solution.csv")
    if not sol:
        raise RuntimeError(f"{out}: no solution.csv")
    status = sol[0].get("status_name", "")
    objective = sum(float(r["obj_value"]) for r in sol)
    switch = _values(out, "Line", "switch_sol")
    if switchable is None:
        switchable = {br.index for br in case.branches}
    opened = sorted(uid for uid in switchable if switch.get(uid, 0.0) < 0.5)
    supply_kw = 1000.0 * sum(_values(out, "Generator", "generation_sol").values())
    vsq = _values(out, "Bus", "vsq_sol")
    ldf_vmin = math.sqrt(min(vsq.values())) if vsq else float("nan")
    lossac = _values(out, "Line", "lossac_sol")
    vac = _values(out, "Bus", "vac_sol")
    return GtoptSolution(
        status=status,
        objective=objective,
        opened=opened,
        supply_kw=supply_kw,
        ldf_loss_kw=supply_kw - case.load_kw,
        ldf_vmin=ldf_vmin,
        ac_loss_kw=1000.0 * sum(lossac.values()) if lossac else None,
        ac_vmin=min(vac.values()) if vac else None,
        wall_s=wall_s,
        solve_s=sum(float(r.get("solve_time_s") or 0.0) for r in sol),
    )


def run_gtopt(
    gtopt: str,
    planning: dict[str, Any],
    work: Path,
    solver: str,
    extra_args: tuple[str, ...] = (),
) -> tuple[Path, float]:
    """Write ``planning`` under ``work`` and solve it; return (out dir, wall)."""
    work.mkdir(parents=True, exist_ok=True)
    case_json = work / "case.json"
    case_json.write_text(json.dumps(planning, indent=1), encoding="utf-8")
    out = work / "out"
    cmd = [gtopt, str(case_json), "-d", str(out), "--solver", solver, *extra_args]
    start = time.perf_counter()
    proc = subprocess.run(  # noqa: S603 - argument list, no shell
        cmd, capture_output=True, text=True, check=False
    )
    wall = time.perf_counter() - start
    (work / "gtopt.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
    if proc.returncode != 0:
        raise RuntimeError(
            f"gtopt failed ({proc.returncode}), log {work / 'gtopt.log'}: "
            f"{proc.stderr[-1500:]}"
        )
    return out, wall


def score(bench: Benchmark, case: MpCase, sol: GtoptSolution, solver: str) -> Score:
    """Exact AC scoring of ``sol`` next to the published optimum."""
    exact = radial_power_flow(case, sol.opened)
    base = radial_power_flow(case, case.tie_indices())
    pub = bench.published
    pub_exact = radial_power_flow(case, pub.opt_open)
    return Score(
        benchmark=bench.name,
        solver=solver,
        opened=sol.opened,
        same_as_published=same_configuration(bench, set(sol.opened)),
        ldf_loss_kw=sol.ldf_loss_kw,
        ldf_vmin=sol.ldf_vmin,
        exact_loss_kw=exact.loss_kw,
        exact_vmin=exact.vmin,
        exact_vmin_bus=exact.vmin_bus,
        gtopt_ac_loss_kw=sol.ac_loss_kw,
        gtopt_ac_vmin=sol.ac_vmin,
        base_exact_loss_kw=base.loss_kw,
        published_loss_kw=pub.opt_loss_kw,
        published_vmin=pub.opt_vmin,
        published_open=list(pub.opt_open),
        published_exact_loss_kw=pub_exact.loss_kw,
        wall_s=sol.wall_s,
        solve_s=sol.solve_s,
    )


def score_json(result: Score) -> str:
    """The score as pretty JSON."""
    return json.dumps(asdict(result), indent=2)


def find_gtopt() -> str:
    """``$GTOPT_BIN`` (required: the runs must use the built solver)."""
    path = os.environ.get("GTOPT_BIN", "")
    if not path or not Path(path).is_file():
        raise RuntimeError("set GTOPT_BIN=<build>/standalone/gtopt")
    return path
