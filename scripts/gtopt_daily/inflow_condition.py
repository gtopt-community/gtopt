# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Join the PCP inflow of the first week with the PLP hydrologies.

The PCP week has one known inflow per river; the weeks after it come from
the PLP hydrologies.  Joined as they are, every hydrology jumps in one
stage from the PCP level to its own historical level.  Planning models do
not do that: the first weeks are a forecast and the scenarios after them
are generated *conditioned* on the recent inflows (PAR(p) models: Maceira,
Hydropower Scheduling Workshop, 2015; ensemble streamflow prediction: Day,
J. Water Resour. Plan. Manage. 111, 1985).  Two steps here:

1. **known weeks** (``known_weeks``, default 1): the first weeks after the
   PCP week keep the mean PCP inflow in every hydrology, with one aperture;
2. **conditioned stages** (``ar1``): in every later stage the inflow *q* of
   a hydrology is written as ``ln q = m + s z`` (*m*, *s*: mean and standard
   deviation of the stage over the hydrologies) and *z* is replaced by the
   conditional AR(1) value ``a z0 + sqrt(1 - a^2) z``, with *z0* the
   standardised PCP level and ``a = rho^days`` from the last known stage to
   this one.  ``a = 1`` is the PCP level, ``a = 0`` the PLP hydrology, so
   the known inflow fades into the historical spread at the pace of each
   river.  *rho* is the correlation of *z* between consecutive weekly
   stages of the PLP hydrologies (every scenario is one historical year).

*z0* is clamped to the range of the hydrologies: a PCP level outside it (a
drier week than any year, or a reach the two models define differently)
moves the scenarios to the driest or wettest year, not beyond the record.
Only the river flows that take PCP inflows are touched; run-of-river
plants keep their PLP energy.
"""

from __future__ import annotations

from collections.abc import Collection, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.dataframe import int32_table

#: ``ar1`` (default): the module's conditioning; ``none``: PLP as is.
CONDITION_MODES = ("ar1", "none")
#: Weekly stage pairs of the PLP base that give the persistence.
PERSISTENCE_PAIRS = 12
#: Below this weight of the known level a stage keeps the PLP hydrologies.
MIN_WEIGHT = 0.01
#: Inflows are floored at this fraction of the stage mean before the log.
LOG_FLOOR = 0.01


@dataclass(frozen=True)
class ConditionOptions:
    """Rules of the junction between the PCP week and the hydrologies."""

    known_weeks: int = 1
    mode: str = "ar1"

    def validate(self) -> None:
        """Raise ``ValueError`` for inconsistent options."""
        if self.known_weeks < 0:
            raise ValueError("known inflow weeks must be >= 0")
        if self.mode not in CONDITION_MODES:
            raise ValueError(f"inflow condition {self.mode!r} not in {CONDITION_MODES}")


@dataclass(frozen=True)
class StageRule:
    """What one (flow, stage) becomes."""

    level: float
    weight: float
    mean: float = 0.0
    std: float = 0.0
    z0: float = 0.0
    floor: float = 0.0


@dataclass
class ConditionReport:
    """What was conditioned."""

    known_stages: list[int] = field(default_factory=list)
    flows: list[dict[str, Any]] = field(default_factory=list)

    def to_json(self) -> dict[str, Any]:
        """JSON-able form."""
        return {"known_stages": self.known_stages, "flows": self.flows}


def stage_means(
    df: pd.DataFrame, durations: Mapping[tuple[int, int], float], keys: Sequence[str]
) -> pd.Series:
    """Hour-weighted mean of ``value`` per (*keys*, stage)."""
    hours = pd.Series(
        [durations[k] for k in zip(df["stage"], df["block"], strict=True)],
        index=df.index,
        dtype=float,
    )
    tmp = df.assign(_wv=df["value"] * hours, _w=hours)
    agg = tmp.groupby([*keys, "stage"])[["_wv", "_w"]].sum()
    return agg["_wv"] / agg["_w"]


def _log(q: np.ndarray, floor: float) -> np.ndarray:
    return np.log(np.maximum(q, floor))


def daily_persistence(weekly: np.ndarray, days: Sequence[float]) -> float:
    """Correlation per day of the standardised log inflow.

    *weekly* is ``[stage][scenario]`` over consecutive stages of *days*
    length.  The pooled lag-1 correlation of the first
    ``PERSISTENCE_PAIRS`` stage pairs with a spread, brought to one day by
    the mean distance between stage centres.  0 without any pair.
    """
    products, gaps = [], []
    zs: list[np.ndarray | None] = []
    for row in weekly:
        floor = LOG_FLOOR * float(row.mean())
        x = _log(row, floor) if floor > 0.0 else np.zeros_like(row)
        zs.append((x - x.mean()) / x.std() if x.std() > 1e-9 else None)
    for i, (a, b) in enumerate(zip(zs, zs[1:])):
        if a is None or b is None:
            continue
        products.append(float(np.mean(a * b)))
        gaps.append(0.5 * (days[i] + days[i + 1]))
        if len(products) == PERSISTENCE_PAIRS:
            break
    rho = float(np.mean(products)) if products else 0.0
    if rho <= 0.0:
        return 0.0
    return float(min(rho, 0.99) ** (1.0 / float(np.mean(gaps))))


def make_rules(
    level: float,
    stages: Mapping[int, np.ndarray],
    gap_days: Mapping[int, float],
    rho_day: float,
) -> dict[int, StageRule]:
    """Rules of the conditioned *stages* (``{stage: value per scenario}``)."""
    rules: dict[int, StageRule] = {}
    z0: float | None = None
    for s in sorted(stages):
        q = stages[s]
        floor = LOG_FLOOR * float(q.mean())
        if floor <= 0.0:
            continue
        x = _log(q, floor)
        mean, std = float(x.mean()), float(x.std())
        if std <= 1e-9:
            continue
        z = (x - mean) / std
        if z0 is None:
            raw = (float(np.log(max(level, floor))) - mean) / std
            z0 = float(np.clip(raw, z.min(), z.max()))
        weight = rho_day ** gap_days[s]
        if weight < MIN_WEIGHT:
            break
        rules[s] = StageRule(level, weight, mean, std, z0, floor)
    return rules


def apply_rules(
    df: pd.DataFrame,
    means: pd.Series,
    keys: Sequence[str],
    rules: Mapping[tuple[int, int], StageRule],
    flow: int | None = None,
) -> pd.DataFrame:
    """*df* with every (flow, stage) of *rules* rewritten.

    *flow* is the flow uid of a one-flow table (aperture files), else the
    ``uid`` column.  A conditioned stage keeps its shape over the blocks:
    all its blocks take the same factor.  A known stage (weight 1) is flat.
    """
    out = df["value"].to_numpy(dtype=float).copy()
    stage = df["stage"].to_numpy()
    uid = np.full(len(df), flow) if flow is not None else df["uid"].to_numpy()
    index = pd.MultiIndex.from_frame(df[[*keys, "stage"]])
    mean_of = means.reindex(index).to_numpy()
    for (u, s), rule in rules.items():
        sel = np.flatnonzero((uid == u) & (stage == s))
        if rule.weight >= 1.0:
            out[sel] = rule.level
            continue
        q = mean_of[sel]
        z = (_log(q, rule.floor) - rule.mean) / rule.std
        znew = rule.weight * rule.z0 + np.sqrt(1.0 - rule.weight**2) * z
        qnew = np.exp(rule.mean + rule.std * znew)
        with np.errstate(divide="ignore", invalid="ignore"):
            out[sel] = np.where(q > 0.0, out[sel] * qnew / q, qnew)
    return df.assign(value=out)


def _rewrite(path: Path, df: pd.DataFrame, schema: pa.Schema) -> None:
    table = pa.Table.from_pandas(df, schema=schema, preserve_index=False)
    pq.write_table(int32_table(table), path, compression="zstd")


def condition_inflows(  # pylint: disable=too-many-arguments,too-many-locals
    out_dir: Path,
    simulation: dict[str, Any],
    flows: Mapping[int, str],
    base_table: pd.DataFrame,
    base_hours: Mapping[tuple[int, int], float],
    base_days: Mapping[int, float],
    first_base_stage: int,
    options: ConditionOptions,
    known_stages: Sequence[int],
) -> ConditionReport:
    """Known weeks and conditioned stages of the *flows* (uid -> name).

    Rewrites ``Flow/discharge.parquet`` and the aperture files of *out_dir*
    and gives the phases with known inflows only one aperture.
    *known_stages*: stage uids of the known weeks after the PCP week.  *base_table* / *base_hours* /
    *base_days*: the PLP inflow table, its block hours and stage days, for
    the persistence from *first_base_stage* on.
    """
    options.validate()
    rep = ConditionReport()
    blocks = simulation["block_array"]
    hours: dict[tuple[int, int], float] = {}
    days: dict[int, float] = {}
    for st in simulation["stage_array"]:
        span = blocks[
            int(st["first_block"]) : int(st["first_block"]) + int(st["count_block"])
        ]
        for b in span:
            hours[(int(st["uid"]), int(b["uid"]))] = float(b["duration"])
        days[int(st["uid"])] = sum(float(b["duration"]) for b in span) / 24.0
    phases = simulation["phase_array"]
    of_phase = [
        [int(s["uid"]) for s in simulation["stage_array"][f : f + n]]
        for f, n in ((int(p["first_stage"]), int(p["count_stage"])) for p in phases)
    ]
    pcp_stages = of_phase[0]
    rep.known_stages = [int(s) for s in known_stages]
    if not flows or (options.mode == "none" and not rep.known_stages):
        return rep

    path = out_dir / "Flow" / "discharge.parquet"
    table = pq.read_table(path)
    df = table.to_pandas()
    means = stage_means(df, hours, ("scenario", "uid"))
    base_means = stage_means(
        base_table[base_table["uid"].isin(list(flows))], base_hours, ("scenario", "uid")
    )
    # days from the end of the last known stage to the centre of each stage
    gap: dict[int, float] = {}
    t = 0.0
    last_known = max([*pcp_stages, *rep.known_stages])
    for s in sorted(days):
        if s > last_known:
            gap[s] = t + 0.5 * days[s]
            t += days[s]
    rules: dict[tuple[int, int], StageRule] = {}
    pcp_days = np.array([days[s] for s in pcp_stages])
    for uid, name in flows.items():
        q = means.xs(uid, level="uid").unstack("stage")
        level = float(np.average(q[pcp_stages].mean().to_numpy(), weights=pcp_days))
        for s in rep.known_stages:
            rules[(uid, s)] = StageRule(level, 1.0)
        row: dict[str, Any] = {"flow": name, "pcp_mean": level}
        if options.mode == "ar1":
            w = base_means.xs(uid, level="uid").unstack("scenario").sort_index()
            w = w[w.index >= first_base_stage]
            rho = daily_persistence(w.to_numpy(), [base_days[int(s)] for s in w.index])
            made = make_rules(
                level, {s: q[s].to_numpy() for s in gap if s in q.columns}, gap, rho
            )
            rules.update({(uid, s): r for s, r in made.items()})
            row["weekly_persistence"] = rho**7
            if made:
                first = made[min(made)]
                row["z0"] = first.z0
                row["weights"] = {str(s): r.weight for s, r in made.items()}
        rep.flows.append(row)
    schema = table.schema
    _rewrite(path, apply_rules(df, means, ("scenario", "uid"), rules), schema)
    for uid, name in flows.items():
        ap = out_dir / "apertures" / "Flow" / f"{name}.parquet"
        if not ap.exists():
            continue
        table = pq.read_table(ap)
        adf = table.to_pandas()
        mine = {k: r for k, r in rules.items() if k[0] == uid}
        new = apply_rules(adf, stage_means(adf, hours, ("uid",)), ("uid",), mine, uid)
        _rewrite(ap, new, table.schema)
    set_known_apertures(
        [
            ph
            for ph, uids in zip(phases[1:], of_phase[1:], strict=True)
            if set(uids) <= set(rep.known_stages)
        ]
    )
    return rep


def set_known_apertures(phases: Collection[dict[str, Any]]) -> None:
    """One aperture in the phases whose inflow is known (PLP does the same)."""
    for ph in phases:
        aps = ph.get("apertures") or []
        if aps:
            ph["apertures"] = [aps[0]]
            ph.pop("aperture_probabilities", None)
