# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Expected nodal marginal cost of a solved gtopt case.

gtopt writes the bus balance dual ``Bus/balance_dual`` per (scenario,
stage, block) already unfolded: divided by probability, discount factor,
block duration and ``1/scale_objective``, so each value is a physical
marginal cost in USD/MWh of that scenario.  Regulated node prices and
planning reports use its **expectation** over the scenario set (in a
mean-CVaR run the duals are first divided by the risk weight of their
scenario, ``risk_measure.csv``):

* ``cmg_mean = Σ_s p_s λ_s``, ``cmg_std = sqrt(Σ_s p_s (λ_s - mean)²)``
  with ``p_s`` the normalised ``probability_factor`` of the scenarios
  (all scenarios of all scenes of an SDDP simulation, or of a
  monolithic run);
* ``energy_mwh = Σ_s p_s Σ_d load_d · h`` the expected served demand at
  the bus, and ``fail_mwh`` the expected unserved demand.

``level="stage"`` first averages the block duals of each scenario with
the block hours as weights (OSE2000's ``BarCMgMed`` of a month), then
takes the expectation; the energy is the stage total.

Time labels: gtopt stages have no calendar year.  With ``first_month``
(``(year, month)`` of the first stage) consecutive monthly stages get
``year`` and ``month``; otherwise ``month`` comes from the stage's
``month`` field when it is set and ``year`` stays null.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pandas as pd
import pyarrow as pa

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.output_reader import open_results
from gtopt_shared.risk_measure import physical_dual_scale, read_risk_measure_csv

__all__ = ["CaseTime", "expected_nodal_cmg", "load_case"]

_MONTHS = {
    name: i + 1
    for i, name in enumerate(
        (
            "january", "february", "march", "april", "may", "june", "july",
            "august", "september", "october", "november", "december",
        )
    )
}  # fmt: skip


@dataclass
class CaseTime:
    """Blocks, stages and scenarios of a planning."""

    block_hours: dict[int, float]
    block_stage: dict[int, int]
    stage_month: dict[int, int | None]
    stage_order: list[int]
    probability: dict[int, float]

    @classmethod
    def from_planning(cls, planning: dict[str, Any]) -> CaseTime:
        """Read the simulation section."""
        sim = planning.get("simulation", {})
        blocks = sim.get("block_array", [])
        hours = {
            int(b.get("uid", i + 1)): float(b.get("duration", 1.0))
            for i, b in enumerate(blocks)
        }
        uids = list(hours)
        block_stage: dict[int, int] = {}
        stage_month: dict[int, int | None] = {}
        order: list[int] = []
        stages = sim.get("stage_array") or [
            {"uid": 1, "first_block": 0, "count_block": len(uids)}
        ]
        for i, st in enumerate(stages):
            suid = int(st.get("uid", i + 1))
            order.append(suid)
            first = int(st.get("first_block", 0))
            count = int(st.get("count_block", len(uids) - first))
            for buid in uids[first : first + count]:
                block_stage[buid] = suid
            month = st.get("month")
            if isinstance(month, str):
                stage_month[suid] = _MONTHS.get(month.strip().lower())
            elif isinstance(month, int) and 1 <= month <= 12:
                stage_month[suid] = month
            else:
                stage_month[suid] = None
        scenarios = sim.get("scenario_array") or [{"uid": 1}]
        raw = {
            int(s.get("uid", i + 1)): float(s.get("probability_factor", 1.0))
            for i, s in enumerate(scenarios)
        }
        total = sum(raw.values())
        if total <= 0:
            raise ValueError("scenario probabilities add up to zero")
        prob = {k: v / total for k, v in raw.items()}
        return cls(hours, block_stage, stage_month, order, prob)

    def calendar(
        self, first_month: tuple[int, int] | None
    ) -> dict[int, tuple[int | None, int | None]]:
        """Stage uid -> (year, month)."""
        out: dict[int, tuple[int | None, int | None]] = {}
        if first_month is not None:
            year, month = first_month
            for suid in self.stage_order:
                out[suid] = (year, month)
                month += 1
                if month > 12:
                    year, month = year + 1, 1
            return out
        return {s: (None, self.stage_month.get(s)) for s in self.stage_order}


def load_case(
    planning_file: str | Path, results_dir: str | Path | None = None
) -> tuple[dict[str, Any], Path]:
    """The planning dict and its results directory.

    The default results directory is ``options.output_directory`` (else
    ``output``) next to the planning file.
    """
    path = Path(planning_file)
    planning = load_case_planning(path)
    if results_dir is not None:
        return planning, Path(results_dir)
    out = planning.get("options", {}).get("output_directory", "output")
    out_path = Path(out)
    return planning, out_path if out_path.is_absolute() else path.parent / out_path


def _ref_map(items: list[dict[str, Any]]) -> dict[Any, int]:
    """Name and uid of each element -> uid."""
    out: dict[Any, int] = {}
    for i, item in enumerate(items):
        uid = int(item.get("uid", i + 1))
        out[uid] = uid
        if "name" in item:
            out[item["name"]] = uid
    return out


def _weighted(df: pd.DataFrame, keys: list[str], cols: list[str]) -> pd.DataFrame:
    """Probability-weighted mean (and std of ``cmg``) over scenarios."""
    work = df.copy()
    for col in cols:
        work[f"_{col}"] = work[col] * work["p"]
    grouped = work.groupby(keys, as_index=False)
    out = grouped[[f"_{c}" for c in cols] + ["p"]].sum()
    for col in cols:
        out[col] = out[f"_{col}"] / out["p"]
    out = out.drop(columns=[f"_{c}" for c in cols])
    if "cmg" in cols:
        merged = work.merge(
            out[[*keys, "cmg"]].rename(columns={"cmg": "_mean"}), on=keys
        )
        merged["_sq"] = merged["p"] * (merged["cmg"] - merged["_mean"]) ** 2
        var = merged.groupby(keys, as_index=False)["_sq"].sum()
        out = out.merge(var, on=keys)
        out["cmg_std"] = (out["_sq"] / out["p"]).clip(lower=0.0).map(math.sqrt)
        out = out.drop(columns=["_sq"])
    return out.drop(columns=["p"])


def expected_nodal_cmg(
    planning: dict[str, Any],
    results_dir: str | Path,
    *,
    level: str = "block",
    first_month: tuple[int, int] | None = None,
) -> pa.Table:
    """The expected nodal marginal cost table (see the module docstring).

    Columns: ``bus_uid, bus, stage, year, month, block, block_hours,
    cmg_mean, cmg_std`` [USD/MWh], ``energy_mwh, fail_mwh``; ``block`` is
    0 and ``block_hours`` the stage hours at ``level="stage"``.
    """
    if level not in ("block", "stage"):
        raise ValueError(f"level must be 'block' or 'stage', not {level!r}")
    time = CaseTime.from_planning(planning)
    system = planning.get("system", {})
    buses = system.get("bus_array", [])
    bus_names = {
        int(b.get("uid", i + 1)): str(b.get("name", "")) for i, b in enumerate(buses)
    }
    bus_ref = _ref_map(buses)
    res = open_results(results_dir)
    duals = res.read_pandas("Bus/balance_dual")
    if duals is None or duals.empty:
        raise ValueError(f"{results_dir}: no Bus/balance_dual output")
    duals = _keys(duals).rename(columns={"value": "cmg", "uid": "bus_uid"})
    # mean-CVaR run: the duals carry the risk weight ζ_s of their scenario
    scale = physical_dual_scale(read_risk_measure_csv(Path(results_dir)))
    unpriced = [s for s, f in scale.items() if f == 0.0 and time.probability.get(s)]
    if unpriced:
        raise ValueError(
            f"{results_dir}: scenarios {unpriced} have no weight in the risk "
            "measure (risk_measure.csv): their marginal costs are not determined"
        )
    duals["cmg"] *= duals["scenario"].map(scale).fillna(1.0)

    energy = _bus_energy(res.read_pandas("Demand/load_sol"), system, bus_ref, "energy")
    fail = _bus_energy(res.read_pandas("Demand/fail_sol"), system, bus_ref, "fail")
    keys = ["scenario", "stage", "block", "bus_uid"]
    df = duals[[*keys, "cmg"]].copy()
    for extra in (energy, fail):
        df = df.merge(extra, on=keys, how="left") if extra is not None else df
    for col in ("energy", "fail"):
        if col not in df:
            df[col] = 0.0
        df[col] = df[col].fillna(0.0)
    df["h"] = df["block"].map(time.block_hours).fillna(1.0)
    df["energy"] = df["energy"] * df["h"]
    df["fail"] = df["fail"] * df["h"]
    df["p"] = df["scenario"].map(time.probability).fillna(0.0)
    df = df[df["p"] > 0]

    if level == "stage":
        df["cmg_h"] = df["cmg"] * df["h"]
        df = df.groupby(["scenario", "stage", "bus_uid", "p"], as_index=False)[
            ["cmg_h", "h", "energy", "fail"]
        ].sum()
        df["cmg"] = df["cmg_h"] / df["h"]
        df["block"] = 0
        keys = ["stage", "block", "bus_uid"]
    else:
        keys = ["stage", "block", "bus_uid"]
    hours = df.groupby(keys, as_index=False)["h"].first()
    out = _weighted(df, keys, ["cmg", "energy", "fail"]).merge(hours, on=keys)
    cal = time.calendar(first_month)
    out["bus"] = out["bus_uid"].map(bus_names).fillna("")
    out["year"] = out["stage"].map(lambda s: cal.get(s, (None, None))[0])
    out["month"] = out["stage"].map(lambda s: cal.get(s, (None, None))[1])
    out = out.sort_values(keys).reset_index(drop=True)
    return pa.table(
        {
            "bus_uid": pa.array(out["bus_uid"], pa.int32()),
            "bus": pa.array(out["bus"], pa.string()),
            "stage": pa.array(out["stage"], pa.int32()),
            "year": pa.array(_nullable_ints(out["year"]), pa.int32()),
            "month": pa.array(_nullable_ints(out["month"]), pa.int32()),
            "block": pa.array(out["block"], pa.int32()),
            "block_hours": pa.array(out["h"], pa.float64()),
            "cmg_mean": pa.array(out["cmg"], pa.float64()),
            "cmg_std": pa.array(out["cmg_std"], pa.float64()),
            "energy_mwh": pa.array(out["energy"], pa.float64()),
            "fail_mwh": pa.array(out["fail"], pa.float64()),
        }
    )


def _nullable_ints(series: pd.Series) -> list[int | None]:
    return [
        None if v is None or (isinstance(v, float) and math.isnan(v)) else int(v)
        for v in series
    ]


def _keys(df: pd.DataFrame) -> pd.DataFrame:
    """Integer key columns (the reader may return categoricals)."""
    df = df.copy()
    if "scenario" not in df:
        df["scenario"] = 1
    for col in ("scenario", "stage", "block", "uid"):
        df[col] = df[col].astype(int)
    df["value"] = df["value"].astype(float)
    return df


def _bus_energy(
    df: pd.DataFrame | None,
    system: dict[str, Any],
    bus_ref: dict[Any, int],
    name: str,
) -> pd.DataFrame | None:
    """Demand stream [MW] summed per bus (``name`` column)."""
    if df is None or df.empty:
        return None
    df = _keys(df)
    demand_bus: dict[int, int] = {}
    for i, dem in enumerate(system.get("demand_array", [])):
        bus = bus_ref.get(dem.get("bus"))
        if bus is not None:
            demand_bus[int(dem.get("uid", i + 1))] = bus
    df["bus_uid"] = df["uid"].map(demand_bus)
    df = df.dropna(subset=["bus_uid"])
    df["bus_uid"] = df["bus_uid"].astype(int)
    out = df.groupby(["scenario", "stage", "block", "bus_uid"], as_index=False)[
        "value"
    ].sum()
    return out.rename(columns={"value": name})
