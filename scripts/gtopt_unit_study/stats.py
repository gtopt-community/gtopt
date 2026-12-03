# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Market statistics of one unit in a solved gtopt run.

Everything is computed per scenario (hydrology) on the case's block grid
and then aggregated: probability-weighted mean and P10 / P50 / P90 across
scenarios.  Units: power MW, energy MWh, prices in the case currency per
MWh, money in the case currency.  ``Bus/balance_dual`` is gtopt's
undiscounted, probability-free price, so the *discounted* revenue
multiplies by each stage's ``discount_factor``.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.case_reader import GtoptCase, TimeGrid
from gtopt_shared.field_sched import find_table_file
from gtopt_shared.results_reader import GtoptResults

logger = logging.getLogger(__name__)

MONTHS = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)

#: Quantiles reported across scenarios.
QUANTILES = (("P10", 0.10), ("P50", 0.50), ("P90", 0.90))

#: Additive per-(scenario, group) sums; the ratios derive from them.
SUM_COLS = (
    "hours",
    "cap_hours",
    "energy",
    "avail",
    "charge",
    "lmp_hours",
    "lmp_gen",
    "lmp_chg",
    "revenue",
    "revenue_disc",
    "opcost",
    "rc_value",
)


class UnitStatsError(ValueError):
    """The unit, its bus or the needed output streams are missing."""


@dataclass
class UnitView:  # pylint: disable=too-many-instance-attributes
    """Where one unit lives in a run (uids resolved from planning.json)."""

    name: str
    kind: str
    bus_uid: int
    capacity: float
    gen_uid: int | None
    dem_uid: int | None = None
    energy: float | None = None
    gcost: float = 0.0
    gen_elem: dict[str, Any] = field(default_factory=dict)

    @property
    def is_storage(self) -> bool:
        """A BESS (charge side present)."""
        return self.dem_uid is not None


# ── case / run helpers ─────────────────────────────────────────────────


def _by_name(items: list[dict[str, Any]], name: str) -> dict[str, Any] | None:
    for it in items:
        if str(it.get("name")) == name:
            return it
    return None


def _bus_uid(planning: dict[str, Any], ref: Any) -> int:
    for bus in planning.get("system", {}).get("bus_array", []) or []:
        if ref in (bus.get("uid"), bus.get("name")):
            return int(bus["uid"])
    raise UnitStatsError(f"bus {ref!r} not found")


def _num(v: Any, default: float = 0.0) -> float:
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    return default


def resolve_unit(planning: dict[str, Any], name: str) -> UnitView:
    """Find ``name`` as a generator or a battery (``<name>_gen`` / ``_dem``)."""
    system = planning.get("system", {}) or {}
    gens = system.get("generator_array", []) or []
    bat = _by_name(system.get("battery_array", []) or [], name)
    if bat is not None:
        gen = _by_name(gens, f"{name}_gen")
        dem = _by_name(system.get("demand_array", []) or [], f"{name}_dem")
        if gen is None or dem is None:
            raise UnitStatsError(
                f"battery {name!r}: {name}_gen / {name}_dem not in the run's "
                "planning.json (read the planning.json gtopt writes)"
            )
        return UnitView(
            name=name,
            kind="bess",
            bus_uid=_bus_uid(planning, bat.get("bus", gen.get("bus"))),
            capacity=_num(bat.get("pmax_discharge"), _num(gen.get("capacity"))),
            gen_uid=int(gen["uid"]),
            dem_uid=int(dem["uid"]),
            energy=_num(bat.get("emax"), _num(bat.get("capacity"))),
            gcost=_num(bat.get("discharge_cost")),
            gen_elem=dict(gen),
        )
    gen = _by_name(gens, name)
    if gen is None:
        raise UnitStatsError(f"unit {name!r} is neither a generator nor a battery")
    return UnitView(
        name=name,
        kind=str(gen.get("type", "generator")),
        bus_uid=_bus_uid(planning, gen.get("bus")),
        capacity=_num(gen.get("capacity"), _num(gen.get("pmax"))),
        gen_uid=int(gen["uid"]),
        gcost=_num(gen.get("gcost")),
        gen_elem=dict(gen),
    )


def block_calendar(case: GtoptCase) -> tuple[np.ndarray, np.ndarray]:
    """Calendar ``(year, month)`` of every block.

    From ``simulation.block_hour_map`` (the hour-level table plp2gtopt
    writes: the year / month holding most of the block's hours) when
    present; otherwise from each stage's ``month`` (year 1 onwards, +1 at
    every month wrap); otherwise year 1, month 0.
    """
    grid = case.grid
    n = grid.n_blocks
    years = np.ones(n, dtype=np.int64)
    months = np.zeros(n, dtype=np.int64)
    ref = (case.planning.get("simulation", {}) or {}).get("block_hour_map")
    if isinstance(ref, str) and ref:
        path = find_table_file(str(case.input_root / ref), case.input_format)
        if path is not None:
            df = pd.read_parquet(path) if ".parquet" in path.name else pd.read_csv(path)
            if {"block", "year", "month"} <= set(df.columns):
                pos = {u: i for i, u in enumerate(grid.block_uids)}
                top = (
                    df.groupby(["block", "year", "month"])
                    .size()
                    .reset_index(name="n")
                    .sort_values("n", ascending=False)
                    .drop_duplicates("block")
                )
                for blk, yr, mo in top[["block", "year", "month"]].to_numpy():
                    k = pos.get(int(blk))
                    if k is not None:
                        years[k], months[k] = int(yr), int(mo)
                return years, months
    year, last = 1, 0
    for st in grid.stages:
        mo = MONTHS.index(st.month.lower()) + 1 if st.month in _MONTH_SET else 0
        if mo and last and mo < last:
            year += 1
        last = mo or last
        years[st.blocks.start : st.blocks.stop] = year
        months[st.blocks.start : st.blocks.stop] = mo
    return years, months


_MONTH_SET = set(MONTHS) | {m.capitalize() for m in MONTHS}


def block_discount(grid: TimeGrid) -> np.ndarray:
    """Stage discount factor of every block."""
    out = np.ones(grid.n_blocks)
    for st in grid.stages:
        out[st.blocks.start : st.blocks.stop] = st.discount_factor
    return out


def block_position(grid: TimeGrid) -> np.ndarray:
    """1-based position of every block inside its stage."""
    out = np.zeros(grid.n_blocks, dtype=np.int64)
    for st in grid.stages:
        out[st.blocks.start : st.blocks.stop] = np.arange(1, st.count_block + 1)
    return out


def weighted_quantile(values: np.ndarray, weights: np.ndarray, q: float) -> float:
    """Quantile of a discrete distribution (linear between sorted points)."""
    vals = np.asarray(values, dtype=float)
    w = np.asarray(weights, dtype=float)
    ok = ~np.isnan(vals)
    vals, w = vals[ok], w[ok]
    if vals.size == 0:
        return float("nan")
    order = np.argsort(vals)
    vals, w = vals[order], w[order]
    total = w.sum()
    if total <= 0:
        return float(np.quantile(vals, q))
    cum = (np.cumsum(w) - 0.5 * w) / total
    return float(np.interp(q, cum, vals))


# ── the statistics ─────────────────────────────────────────────────────


@dataclass
class UnitSeries:
    """Per-block arrays ``(n_scenarios, n_blocks)`` of one unit."""

    gen: np.ndarray
    charge: np.ndarray
    lmp: np.ndarray
    avail: np.ndarray
    rc: np.ndarray


def unit_series(case: GtoptCase, res: GtoptResults, unit: UnitView) -> UnitSeries:
    """Read the unit's generation / charge, its bus price and availability."""
    if not res.has("Bus", "balance_dual"):
        raise UnitStatsError(
            f"{res.out_dir}: Bus/balance_dual missing (write_out must include dual)"
        )
    gen = res.block_of("Generator", "generation_sol", unit.gen_uid)
    charge = (
        res.block_of("Demand", "load_sol", unit.dem_uid)
        if unit.is_storage
        else np.zeros_like(gen)
    )
    lmp = res.block_of("Bus", "balance_dual", unit.bus_uid)
    if unit.is_storage:
        avail = np.full_like(gen, unit.capacity)
    else:
        avail = case.field("Generator", unit.gen_elem, "pmax", default=unit.capacity)
        avail = np.clip(np.where(np.isnan(avail), unit.capacity, avail), 0.0, None)
    rc = res.block_of("Generator", "generation_rc", unit.gen_uid)
    return UnitSeries(gen=gen, charge=charge, lmp=lmp, avail=avail, rc=rc)


def block_frame(case: GtoptCase, series: UnitSeries, unit: UnitView) -> pd.DataFrame:
    """Long frame: one row per (scenario, block) with the additive sums."""
    grid = case.grid
    dur = np.asarray(grid.durations, dtype=float)
    disc = block_discount(grid)
    years, months = block_calendar(case)
    pos = block_position(grid)
    stage_uid = np.array([grid.stages[k].uid for k in grid.stage_of_block()])
    rows = []
    for s, suid in enumerate(grid.scenario_uids):
        g, c, lam = series.gen[s], series.charge[s], series.lmp[s]
        net = g - c
        rows.append(
            pd.DataFrame(
                {
                    "scenario": suid,
                    "hydrology": grid.hydrologies[s],
                    "probability": grid.probabilities[s],
                    "stage": stage_uid,
                    "block": np.asarray(grid.block_uids),
                    "block_in_stage": pos,
                    "year": years,
                    "month": months,
                    "duration": dur,
                    "lmp": lam,
                    "gen_mw": g,
                    "charge_mw": c,
                    "hours": dur,
                    "cap_hours": unit.capacity * dur,
                    "energy": g * dur,
                    "avail": series.avail[s] * dur,
                    "charge": c * dur,
                    "lmp_hours": lam * dur,
                    "lmp_gen": lam * g * dur,
                    "lmp_chg": lam * c * dur,
                    "revenue": lam * net * dur,
                    "revenue_disc": lam * net * dur * disc,
                    "opcost": unit.gcost * g * dur,
                    "rc_value": series.rc[s] * dur,
                }
            )
        )
    return pd.concat(rows, ignore_index=True)


def _ratios(df: pd.DataFrame, unit: UnitView) -> pd.DataFrame:
    out = df.copy()

    def div(a: pd.Series, b: pd.Series) -> pd.Series:
        return a / b.where(b != 0)

    out["generation_gwh"] = out["energy"] / 1e3
    out["capacity_factor"] = div(out["energy"], out["cap_hours"])
    out["bus_avg_lmp"] = div(out["lmp_hours"], out["hours"])
    out["capture_price"] = div(out["lmp_gen"], out["energy"])
    out["capture_ratio"] = div(out["capture_price"], out["bus_avg_lmp"])
    out["margin"] = out["revenue"] - out["opcost"]
    if unit.is_storage:
        out["charge_gwh"] = out["charge"] / 1e3
        out["charge_price"] = div(out["lmp_chg"], out["charge"])
        out["spread"] = out["capture_price"] - out["charge_price"]
        out["cycles"] = out["energy"] / (unit.energy or np.nan)
        out["roundtrip"] = div(out["energy"], out["charge"])
    else:
        out["curtailment_gwh"] = (out["avail"] - out["energy"]).clip(lower=0) / 1e3
        share = div(out["avail"] - out["energy"], out["avail"])
        out["curtailment_share"] = share.clip(lower=0.0)
    return out


def aggregate(blocks: pd.DataFrame, unit: UnitView, keys: list[str]) -> pd.DataFrame:
    """Per-scenario sums over ``keys`` plus mean / P10 / P50 / P90 rows.

    The ``mean`` row sums the probability-weighted additive columns and
    derives its ratios from them; quantile rows take the quantile of each
    column across scenarios (so they are not mutually consistent).
    """
    grp = ["scenario", "hydrology", "probability", *keys]
    per = blocks.groupby(grp, dropna=False)[list(SUM_COLS)].sum().reset_index()
    per = _ratios(per, unit)
    per.insert(0, "statistic", "scenario")
    groups: list[tuple[dict[str, Any], pd.DataFrame]]
    if keys:
        groups = []
        for key_vals, sub in per.groupby(keys, dropna=False):
            vals = key_vals if isinstance(key_vals, tuple) else (key_vals,)
            groups.append((dict(zip(keys, vals, strict=True)), sub))
    else:
        groups = [({}, per)]
    metric_cols = [c for c in per.columns if c not in grp and c != "statistic"]
    stats = []
    for key_row, sub in groups:
        w = sub["probability"].to_numpy(dtype=float)
        w = w / w.sum() if w.sum() > 0 else np.full(len(sub), 1 / len(sub))
        mean = (sub[list(SUM_COLS)].to_numpy(dtype=float) * w[:, None]).sum(axis=0)
        row: dict[str, Any] = dict(zip(SUM_COLS, mean, strict=True)) | key_row
        mrow = _ratios(pd.DataFrame([row]), unit)
        mrow["statistic"] = "mean"
        stats.append(mrow)
        for label, q in QUANTILES:
            qrow: dict[str, Any] = {
                c: weighted_quantile(sub[c].to_numpy(dtype=float), w, q)
                for c in metric_cols
            }
            qrow |= key_row
            qrow["statistic"] = label
            stats.append(pd.DataFrame([qrow]))
    out = pd.concat([per, *stats], ignore_index=True)
    out["scenario"] = out["scenario"].astype("object")
    return out


@dataclass
class UnitStats:
    """All the tables of one unit in one run."""

    unit: UnitView
    blocks: pd.DataFrame
    total: pd.DataFrame
    by_year: pd.DataFrame
    by_month: pd.DataFrame
    by_year_month: pd.DataFrame
    by_block: pd.DataFrame
    duals: dict[str, float]


def _extra_duals(res: GtoptResults, unit: UnitView, w: np.ndarray) -> dict[str, float]:
    """Probability-weighted sums of the unit's optional dual streams."""
    out: dict[str, float] = {}
    grid = res.grid
    dur = np.asarray(grid.durations, dtype=float)
    for cls, fld, uid in (
        ("Generator", "capacity_dual", unit.gen_uid),
        ("Generator", "generation_rc", unit.gen_uid),
    ):
        if uid is None or not res.has(cls, fld):
            continue
        arr = res.block_of(cls, fld, uid)
        out[f"{cls}/{fld} (sum x duration, mean)"] = float((arr * dur).sum(axis=1) @ w)
    return out


def compute_unit_stats(
    case: GtoptCase, results_dir: str | Path, unit_name: str
) -> UnitStats:
    """Statistics of ``unit_name`` in the run written to ``results_dir``.

    ``case`` is the (derived) planning the run solved; batteries are
    resolved through the run's own ``planning.json`` (expanded into
    ``<name>_gen`` / ``<name>_dem``) when it exists.
    """
    rdir = Path(results_dir)
    planning = case.planning
    run_planning = rdir / "planning.json"
    if run_planning.is_file():
        planning = GtoptCase.load(run_planning).planning
    unit = resolve_unit(planning, unit_name)
    if not unit.is_storage:
        # Availability comes from the input planning (pmax schedule).
        src = _by_name(case.elements("generator_array"), unit_name)
        if src is not None:
            unit.gen_elem = dict(src)
    res = GtoptResults(rdir, case.grid)
    series = unit_series(case, res, unit)
    blocks = block_frame(case, series, unit)
    w = np.asarray(case.grid.probabilities, dtype=float)
    w = w / w.sum() if w.sum() > 0 else w
    return UnitStats(
        unit=unit,
        blocks=blocks,
        total=aggregate(blocks, unit, []),
        by_year=aggregate(blocks, unit, ["year"]),
        by_month=aggregate(blocks, unit, ["month"]),
        by_year_month=aggregate(blocks, unit, ["year", "month"]),
        by_block=aggregate(blocks, unit, ["block_in_stage"]),
        duals=_extra_duals(res, unit, w),
    )
