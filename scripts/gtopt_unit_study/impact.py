# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""System impact of a new unit: base run vs run with the unit.

* expected total cost (SDDP upper bound of the final simulation pass, and
  the lower bound) of both runs and the delta;
* time-weighted average LMP at the unit's bus and at its neighbours (buses
  one line away), per scenario and expected;
* energy displaced by technology (generator ``type``), expected GWh.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.results_reader import GtoptResults

from .convergence import RunSummary


def neighbours(planning: dict[str, Any], bus_uid: int) -> list[int]:
    """Uids of the buses one line away from ``bus_uid`` (sorted)."""
    system = planning.get("system", {}) or {}
    index: dict[Any, int] = {}
    for bus in system.get("bus_array", []) or []:
        index[bus.get("uid")] = int(bus["uid"])
        index[bus.get("name")] = int(bus["uid"])
    out: set[int] = set()
    for line in system.get("line_array", []) or []:
        a, b = index.get(line.get("bus_a")), index.get(line.get("bus_b"))
        if a is None or b is None:
            continue
        if a == bus_uid and b != bus_uid:
            out.add(b)
        elif b == bus_uid and a != bus_uid:
            out.add(a)
    return sorted(out)


def _bus_names(planning: dict[str, Any]) -> dict[int, str]:
    return {
        int(b["uid"]): str(b.get("name", b["uid"]))
        for b in planning.get("system", {}).get("bus_array", []) or []
    }


def _weights(case: GtoptCase) -> np.ndarray:
    w = np.asarray(case.grid.probabilities, dtype=float)
    return w / w.sum() if w.sum() > 0 else np.full(len(w), 1.0 / max(len(w), 1))


def lmp_change(
    case: GtoptCase,
    base: GtoptResults,
    new: GtoptResults,
    buses: list[int],
) -> pd.DataFrame:
    """Average LMP per bus and scenario, base vs new, with the deltas."""
    dur = np.asarray(case.grid.durations, dtype=float)
    hours = dur.sum()
    names = _bus_names(case.planning)
    w = _weights(case)
    rows = []
    for bus in buses:
        lb = base.block_of("Bus", "balance_dual", bus) @ dur / hours
        ln = new.block_of("Bus", "balance_dual", bus) @ dur / hours
        for s, suid in enumerate(case.grid.scenario_uids):
            rows.append(
                {
                    "bus_uid": bus,
                    "bus": names.get(bus, str(bus)),
                    "scenario": suid,
                    "lmp_base": lb[s],
                    "lmp_new": ln[s],
                }
            )
        rows.append(
            {
                "bus_uid": bus,
                "bus": names.get(bus, str(bus)),
                "scenario": "mean",
                "lmp_base": float(lb @ w),
                "lmp_new": float(ln @ w),
            }
        )
    out = pd.DataFrame(rows)
    out["delta"] = out["lmp_new"] - out["lmp_base"]
    base_lmp = out["lmp_base"].where(out["lmp_base"] != 0)
    out["delta_pct"] = 100.0 * out["delta"] / base_lmp
    return out


def _gen_by_type(
    case: GtoptCase, res: GtoptResults, types: dict[int, str]
) -> pd.Series:
    """Expected energy [GWh] per generator type of one run."""
    df = res.table("Generator", "generation_sol")
    if df is None or df.empty:
        return pd.Series(dtype=float)
    dur = dict(zip(case.grid.block_uids, case.grid.durations, strict=True))
    w = dict(zip(case.grid.scenario_uids, _weights(case), strict=True))
    energy = (
        df["value"].to_numpy(dtype=float)
        * df["block"].map(dur).fillna(0.0).to_numpy(dtype=float)
        * df["scenario"].map(w).fillna(0.0).to_numpy(dtype=float)
    )
    tech = df["uid"].map(types).fillna("other")
    return pd.Series(energy / 1e3).groupby(tech.to_numpy()).sum()


def gen_types(planning: dict[str, Any], storage_names: set[str]) -> dict[int, str]:
    """Generator uid -> technology (``type``; storage for battery gens)."""
    out: dict[int, str] = {}
    for gen in planning.get("system", {}).get("generator_array", []) or []:
        name = str(gen.get("name", ""))
        if name.endswith("_gen") and name[:-4] in storage_names:
            out[int(gen["uid"])] = "storage"
        else:
            out[int(gen["uid"])] = str(gen.get("type") or "other")
    return out


def displaced_dispatch(
    case: GtoptCase,
    base: GtoptResults,
    new: GtoptResults,
    planning_new: dict[str, Any],
) -> pd.DataFrame:
    """Expected generation by technology, base vs new, and the delta."""
    storage = {
        str(b.get("name"))
        for b in planning_new.get("system", {}).get("battery_array", []) or []
    }
    types = gen_types(planning_new, storage)
    gb = _gen_by_type(case, base, types)
    gn = _gen_by_type(case, new, types)
    out = pd.concat([gb.rename("gwh_base"), gn.rename("gwh_new")], axis=1).fillna(0.0)
    out["delta_gwh"] = out["gwh_new"] - out["gwh_base"]
    out.index.name = "technology"
    return out.sort_values("delta_gwh").reset_index()


@dataclass
class SystemImpact:
    """System-level tables of the new unit."""

    cost: pd.DataFrame
    lmp: pd.DataFrame
    dispatch: pd.DataFrame


def cost_delta(base: RunSummary, runs: list[RunSummary]) -> pd.DataFrame:
    """Final LB / UB of every with-unit run against the base, and deltas.

    The upper bound (simulated expected cost of the run's own policy) is
    the comparable figure; a hot-started run's lower bound is not a bound
    of the new system when the loaded cuts overestimate its future cost.
    """
    rows = []
    for run in runs:
        for what in ("lower_bound", "upper_bound"):
            b, n = getattr(base, what), getattr(run, what)
            rows.append(
                {
                    "run": run.label,
                    "quantity": what,
                    "base": b,
                    "with_unit": n,
                    "delta": n - b,
                    "delta_pct": 100.0 * (n - b) / b if b else float("nan"),
                }
            )
    return pd.DataFrame(rows)


def system_impact(
    case: GtoptCase,
    base_dir: str | Path,
    new_dir: str | Path,
    bus_uid: int,
    base_run: RunSummary,
    new_runs: list[RunSummary],
) -> SystemImpact:
    """Every system-impact table of a base / with-unit pair of runs."""
    base = GtoptResults(base_dir, case.grid)
    new = GtoptResults(new_dir, case.grid)
    planning_new = case.planning
    run_planning = Path(new_dir) / "planning.json"
    if run_planning.is_file():
        planning_new = GtoptCase.load(run_planning).planning
    buses = [bus_uid, *neighbours(case.planning, bus_uid)]
    return SystemImpact(
        cost=cost_delta(base_run, new_runs),
        lmp=lmp_change(case, base, new, buses),
        dispatch=displaced_dispatch(case, base, new, planning_new),
    )
