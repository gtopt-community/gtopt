# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Earlier service dates of PLP elements (``build --service-dates``).

The service dates of a PLP case can be months late.  The table (CSV with the
columns ``class``, ``name``, ``date``, ``source``) gives a better date for a
``battery`` or a ``generator`` of the PLP base; every stage that starts on or
after it and where the PLP has less than full service is filled:

- battery: the full power of the PLP schedule;
- generator: the PLP values of the same calendar month of the first year in
  full service (a solar profile keeps its season), by hour of day; the
  nearest month when the horizon has no such month.

Without a table, :func:`week_service_dates` gives the same treatment to the
renewable plants that already run in the PCP week: a PLP zero before the
plant's first PLP stage is a late date, not an outage.  Fuel plants are left
alone: their PLP zeros follow the fuel contracts of each variant.

A listed generator the PLP keeps at 0 MW in every stage (below 1 % of its
PCP power: Teno Gas has 0.07 of 44 MW in some months) takes its largest
power of the PCP week from the date on: the row says the plant is available
(a diesel unit the PLP leaves out, for example).

A date never delays an element: stages where the PLP already has it in full
service are not changed, and phase 0 (the PCP week) is never touched.
"""

from __future__ import annotations

import csv
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from datetime import date, datetime
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.dataframe import int32_table

from gtopt_daily.names import match_names

COLUMNS = ("class", "name", "date", "source")
#: class -> (input directory, system array, schedule fields)
CLASSES: dict[str, tuple[str, str, tuple[str, ...]]] = {
    "battery": ("Battery", "battery_array", ("pmax_discharge", "pmax_charge")),
    "generator": ("Generator", "generator_array", ("pmax",)),
}
#: a stage below this share of the element's peak is not in full service
NO_POWER = 0.01
FULL_SERVICE = 0.9


@dataclass(frozen=True)
class ServiceDate:
    """One row of the table."""

    cls: str
    name: str
    day: date
    source: str


def load_service_dates(path: Path) -> list[ServiceDate]:
    """Rows of the CSV table; ``ValueError`` on a bad one."""
    with Path(path).open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        missing = set(COLUMNS) - set(reader.fieldnames or ())
        if missing:
            raise ValueError(f"{path}: missing columns {sorted(missing)}")
        rows: list[ServiceDate] = []
        seen: set[tuple[str, str]] = set()
        for r in reader:
            key = (r["class"].strip(), r["name"].strip())
            where = f"{path}:{reader.line_num}"
            if key[0] not in CLASSES:
                raise ValueError(f"{where}: class {key[0]!r} not in {sorted(CLASSES)}")
            if key in seen:
                raise ValueError(f"{where}: {key[0]} {key[1]!r} is repeated")
            seen.add(key)
            try:
                day = date.fromisoformat(r["date"].strip())
            except ValueError as exc:
                raise ValueError(f"{where}: date {r['date']!r}: {exc}") from exc
            rows.append(ServiceDate(*key, day, (r["source"] or "").strip()))
    return rows


def week_service_dates(
    pcp_system: Mapping[str, Any],
    system: Mapping[str, Any],
    aliases: Mapping[str, str] | None,
    day: date,
) -> list[ServiceDate]:
    """A row per renewable generator with power in the PCP week *day*."""
    running = [
        g["name"]
        for g in pcp_system.get("generator_array", [])
        if str(g.get("type", "")).startswith("renewable") and _has_power(g.get("pmax"))
    ]
    plp = [g["name"] for g in system.get("generator_array", [])]
    hits = match_names("generator", running, plp, aliases).mapping
    return [
        ServiceDate("generator", plp_name, day, "in service in the PCP week")
        for plp_name in hits.values()
    ]


def week_power(pcp_system: Mapping[str, Any]) -> dict[str, float]:
    """Largest power [MW] of every PCP generator in its week, by name."""
    return {
        g["name"]: _peak(g.get("pmax")) for g in pcp_system.get("generator_array", [])
    }


def _peak(value: Any) -> float:
    if isinstance(value, (list, tuple)):
        return max((_peak(v) for v in value), default=0.0)
    return float(value) if isinstance(value, (int, float)) else 0.0


def _has_power(value: Any) -> bool:
    if isinstance(value, (list, tuple)):
        return any(_has_power(v) for v in value)
    return isinstance(value, (int, float)) and value > 0


def apply_service_dates(
    rows: Sequence[ServiceDate],
    system: Mapping[str, Any],
    out_dir: Path,
    stages: Sequence[Any],
    hours: Mapping[int, np.ndarray],
    phase0_stages: int,
    week_mw: Mapping[str, float] | None = None,
) -> dict[str, dict[str, Any]]:
    """Fill the stashed PLP schedules (``<field>.plp.parquet``) in place.

    *week_mw*: power [MW] of the PCP week by generator name (the same in both
    models), for the listed generators without any power in the PLP.

    *stages* are the layout stages (``start``), *hours* the hour offsets of
    every block uid.  Returns ``{"class:name": what changed}``.
    """
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    report: dict[str, dict[str, Any]] = {}
    for cls, (sub, arr, fields) in CLASSES.items():
        mine = [r for r in rows if r.cls == cls]
        if not mine:
            continue
        uids = {e["name"]: int(e["uid"]) for e in system.get(arr, [])}
        unknown = sorted(r.name for r in mine if r.name not in uids)
        if unknown:
            raise ValueError(f"service dates: no PLP {cls} named {', '.join(unknown)}")
        for fld in fields:
            path = Path(out_dir) / sub / f"{fld}.plp.parquet"
            if not path.exists():
                continue
            df = pq.read_table(path).to_pandas()
            for r in mine:
                mask = (df["uid"] == uids[r.name]).to_numpy()
                if not mask.any():
                    continue  # a constant: in service in every stage
                values, filled = _fill(
                    df[mask], r, stages, hours, phase0_stages, cls == "battery"
                )
                mw = (week_mw or {}).get(r.name, 0.0)
                if cls == "generator" and values.max() < NO_POWER * mw:
                    values, filled = _constant(df[mask], r, stages, phase0_stages, mw)
                if not filled:
                    continue
                df.loc[mask, "value"] = values
                rec = report.setdefault(
                    f"{cls}:{r.name}", {"date": r.day.isoformat(), "source": r.source}
                )
                rec[fld] = filled
            pq.write_table(
                int32_table(pa.Table.from_pandas(df, preserve_index=False)),
                path,
                compression="zstd",
            )
    return report


def _fill(
    rows: pd.DataFrame,
    row: ServiceDate,
    stages: Sequence[Any],
    hours: Mapping[int, np.ndarray],
    phase0_stages: int,
    flat: bool,
) -> tuple[np.ndarray, list[int]]:
    """New values of one element's rows and the stages that changed."""
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    values = rows["value"].to_numpy(dtype=float, copy=True)
    stage = rows["stage"].to_numpy(dtype=int)
    top = float(values.max())
    if top <= 0:
        return values, []
    peak = pd.Series(values).groupby(stage).max()
    if flat:
        full_from = int(peak.index[peak >= FULL_SERVICE * top].min())
    else:
        # the first stage may be a partial month: full from the one after it
        on = [int(s) for s in peak.index[peak > 0]]
        full_from = on[1] if len(on) > 1 and on[0] > phase0_stages + 1 else on[0]
    start = datetime(row.day.year, row.day.month, row.day.day)
    todo = [
        s
        for s in range(phase0_stages + 1, full_from)
        if stages[s - 1].start >= start and s in peak.index
    ]
    for s in todo:
        here = stage == s
        if flat:
            values[here] = top
            continue
        # the same calendar month, else the nearest one (first year first)
        month = stages[s - 1].start.month
        _, src = min(
            (_month_gap(stages[k - 1].start.month, month), k)
            for k in range(full_from, len(stages) + 1)
            if k in peak.index
        )
        values[here] = _profile_values(rows, stage, src, here, hours)
    return values, todo


def _constant(
    rows: pd.DataFrame,
    row: ServiceDate,
    stages: Sequence[Any],
    phase0_stages: int,
    mw: float,
) -> tuple[np.ndarray, list[int]]:
    """*mw* in every stage that starts on the date or later."""
    stage = rows["stage"].to_numpy(dtype=int)
    start = datetime(row.day.year, row.day.month, row.day.day)
    todo = [
        s
        for s in range(phase0_stages + 1, len(stages) + 1)
        if stages[s - 1].start >= start and s in stage
    ]
    return np.where(np.isin(stage, todo), mw, 0.0), todo


def _month_gap(a: int, b: int) -> int:
    return min((a - b) % 12, (b - a) % 12)


def _profile_values(
    rows: pd.DataFrame,
    stage: np.ndarray,
    src: int,
    here: np.ndarray,
    hours: Mapping[int, np.ndarray],
) -> np.ndarray:
    """Hour-of-day values of stage *src* on the blocks of the rows *here*."""
    cols = [c for c in ("scenario", "block", "value") if c in rows.columns]
    ref = rows.loc[stage == src, cols]
    if "block" not in rows.columns:
        return np.full(int(here.sum()), float(ref["value"].mean()))
    day = np.zeros(24)
    weight = np.zeros(24)
    for blk, val in zip(ref["block"], ref["value"], strict=True):
        np.add.at(day, hours[int(blk)] % 24, float(val))
        np.add.at(weight, hours[int(blk)] % 24, 1.0)
    day = np.divide(day, weight, out=np.zeros(24), where=weight > 0)
    return np.array(
        [float(day[hours[int(b)] % 24].mean()) for b in rows.loc[here, "block"]]
    )
