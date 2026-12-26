# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Week blocks for the SDDP stage (``gtopt-daily coarsen``).

``gtopt-daily build`` writes the PCP week with 168 hourly blocks, which
the week MIP needs.  The SDDP only needs the value of the states at the
end of the week, so this module derives a second case directory whose
week has a few load blocks.  The hourly case is not touched; both end
the week on the same states, so the cuts trained on the block case serve
the hourly MIP.

Two week shapes (*week_mode*):

``typical_day`` (default)
    one stage for the week: a typical day, each block the same hours of
    the 7 days (``2h``: 12 blocks of 14 h), as week 2 of the daily case;
``days``
    the 7 daily stages, each with its chronological blocks;
``workday_holiday``
    two typical days, as week 2 of ``gtopt-daily build --week2-blocks
    workday_holiday``: the working days (Monday to Friday, by the dates of
    the block-hour map or of the ``uc_day_<YYYYMMDD>`` stage names) on the
    ``workday_grid`` cells (default ``sscc_cne12``, 12 blocks from
    midnight), then the holidays on the ``holiday_grid`` cells (default
    ``sscc_cne``, 9 blocks from 23:00, ``Stage.start_hour = 23``).  Both
    stages carry ``period_hours = 24``, one ``cycle_group`` (an id unused
    in the case) and ``cycle_weight`` = their number of days.

A later stage that is already a typical day of 24 hour-of-day blocks
(week 2 of the daily case) is joined on the same hours.

Rules:

* ``[stage, block]`` tables and inline ``[stage][block]`` lists: the
  duration-weighted mean of the hours that have a row (rates keep their
  meaning); status fields (``active``, ``in_service``) and integer
  columns are rounded back, and the mixed cells are counted;
* per-stage values of a week joined in one stage: the last day (end
  bounds), the sum for ``max_offtake`` / ``min_offtake``, on if any day
  is on for ``active`` / ``active_stages``;
* later blocks and stages keep their data and are renumbered everywhere
  (tables, apertures, block-hour map, ``for(...)`` ranges);
* a ``for(block in ...)`` range must be a union of new blocks, else it is
  an error; only an end-of-block row (``efin``) on one hour moves to the
  new block that ends with that hour (the last hour of the week: to the
  last block of the week);
* ``typical_day``: the daily energy budgets (``daily_sum``) become one
  weekly budget, ``sum{b in stage} dur[b] * (...)``, with the sum of the
  daily limits; the rows of one gas contract (``Gas_MaxOpDay<k>_<name>``)
  are joined in one;
* ``workday_holiday``: the same budgets, one per typical day (a stage
  row cannot span two stages): ``<name>_workday`` with the sum of the
  limits of the working days, ``<name>_holiday`` with the holidays',
  each active on its stage only; a gas-day row (06:00 to 06:00) counts
  for the day that holds most of its hours.  The week total is kept, but
  energy cannot move between the two day types;
* end-of-stage values (``last``): the last typical stage of the week
  takes the week's last day (its end is the end of the week), the others
  their own last day;
* rows with a ``<variable>_prev`` term are hourly ramps: the change of a
  block mean is not bounded by the hourly ramp, so they are switched off;
* the limits of ``--instructions`` are written again for the new blocks
  (``gtopt_daily.instructions``).  In a case without the ``.tampl`` copy they
  keep the blocks whose hours all have the limit; without one, or for a limit
  on a day, they are off;
* daily rows that count start-ups or shut-downs (a crew limit) are
  switched off too: a block that joins the same hours of several days has
  no start or stop to count.  The hourly week MIP keeps them.
"""

from __future__ import annotations

import copy
import json
import re
import shutil
from collections.abc import Collection, Sequence
from dataclasses import dataclass, field
from datetime import date
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_daily.calendar import (
    DAY_HOLIDAY,
    DAY_WORKDAY,
    LayoutOptions,
    set_periodic_storage,
)
from gtopt_daily.day_types import DayTypes, block_demand, classify_days, day_profiles
from gtopt_daily.instructions import FILE_MARK, rewrite_instructions
from gtopt_daily.uc_grid import day_cells, parse_day_grid
from gtopt_shared.cyclic_reservoirs import refresh_auto_bounds
from gtopt_shared.agreement_files import (
    MONTH_END_LIST,
    agreement_files,
    split_agreements,
)
from gtopt_shared.case_files import merge_system_files
from gtopt_shared.dataframe import int32_table
from gtopt_shared.json_input import load_json

#: Default blocks of a day.  ``days`` mode needs a break at 06:00 (gas day).
DEFAULT_BREAKS = "2h"
WEEK_MODES = ("typical_day", "days", "workday_holiday")

_STATUS_FIELDS = frozenset({"active", "in_service"})
_SKIP = frozenset({"results", "results_sddp", "results_mip", "SHA256SUMS"})
_RANGE_RX = re.compile(r"\bblock\s+in\s+(\{[^}]*\}|\d+\s*\.\.\s*\d+)")
_STAGE_RX = re.compile(r"\bstage\s+in\s+(\{[^}]*\}|\d+\s*\.\.\s*\d+)")
_PREV_RX = re.compile(r"\.\w+_prev\b")
#: start-up / shut-down variables: events between consecutive hours
_START_RX = re.compile(r"\.(?:startup|shutdown)\b")
_GAS_DAY_RX = re.compile(r"^(Gas_MaxOp)Day\d+(_.*)$")
_LIMIT_RX = re.compile(r"^(?P<lhs>.*?)(?P<op><=|>=)\s*(?P<rhs>[-+0-9.eE]+)\s*$", re.S)
_SUM_FIELDS = frozenset({"max_offtake", "min_offtake"})
_ANY_FIELDS = frozenset({"active", "active_stages"})
_DATE_RX = re.compile(r"(\d{8})$")


def parse_breaks(spec: str) -> list[int]:
    """Start hours of the blocks of a day: a grid name, ``<p>h`` or a list.

    The grid must start at 0 (the daily stages start at midnight); the
    wrapping grids serve the typical days of ``workday_holiday`` only.
    """
    hours = parse_day_grid(spec)
    if hours[0] != 0:
        raise ValueError(
            f"week blocks {spec!r}: the grid must start at 0 (a wrapping grid "
            "only as --workday-grid / --holiday-grid)"
        )
    return hours


@dataclass
class BlockMap:
    """Old blocks and stages -> new ones."""

    #: old block uid -> new block uid, and the old durations
    new_of: dict[int, int] = field(default_factory=dict)
    duration: dict[int, float] = field(default_factory=dict)
    #: new block uid -> old block uids, in order
    members: dict[int, list[int]] = field(default_factory=dict)
    #: old stage uid -> new stage uid
    stage_of: dict[int, int] = field(default_factory=dict)
    blocks: list[dict[str, Any]] = field(default_factory=list)
    stages: list[dict[str, Any]] = field(default_factory=list)
    #: per new stage: the old stage indices it joins
    joined: list[list[int]] = field(default_factory=list)
    #: per new stage and block: (old stage index, position) of its hours
    groups: list[list[list[tuple[int, int]]]] = field(default_factory=list)
    #: number of blocks of every old stage
    counts: list[int] = field(default_factory=list)
    #: old stages of the week (phase 0) and new stages they become
    n_week: int = 0
    n_week_new: int = 0
    #: per new stage: the old stage index whose end-of-stage values it
    #: takes, and its day type (``workday_holiday``; else None)
    last_of: list[int] = field(default_factory=list)
    day_types: list[str | None] = field(default_factory=list)
    #: old block uid -> old stage index
    block_stage: dict[int, int] = field(default_factory=dict)
    #: days of the week: (old stage index, offset of the first block) and
    #: the old block uids of each day
    week_days: list[tuple[int, int]] = field(default_factory=list)
    day_blocks: list[list[int]] = field(default_factory=list)

    def week_day_indices(self, stages: Collection[int]) -> list[int]:
        """Indices into :attr:`week_days` of the days of the old *stages*."""
        return [k for k, (s, _) in enumerate(self.week_days) if s in stages]

    def last_uid(self, sim_stages: Sequence[dict[str, Any]]) -> dict[int, int]:
        """New stage uid -> old stage uid of its end-of-stage values."""
        return {k + 1: int(sim_stages[s]["uid"]) for k, s in enumerate(self.last_of)}


@dataclass
class CoarsenReport:
    """What :func:`coarsen_case` changed."""

    breaks: list[int]
    week_mode: str = "typical_day"
    week_blocks: tuple[int, int] = (0, 0)
    total_blocks: tuple[int, int] = (0, 0)
    files: int = 0
    inline_lists: int = 0
    mixed_status: dict[str, int] = field(default_factory=dict)
    ramp_rows_off: list[str] = field(default_factory=list)
    start_rows_off: list[str] = field(default_factory=list)
    #: limits by hour (``--instructions``) that lose the blocks they cut
    hour_rows_cut: list[str] = field(default_factory=list)
    #: limits by hour or by day that no week block can hold
    hour_rows_off: list[str] = field(default_factory=list)
    #: ``--instructions`` written again for the new blocks
    instructions: list[dict[str, Any]] = field(default_factory=list)
    end_rows_moved: int = 0
    weekly_budgets: list[str] = field(default_factory=list)
    #: ``workday_holiday``: how the days were typed; periodic_storage note
    day_types: dict[str, Any] = field(default_factory=dict)
    periodic_storage: str = ""

    def to_json(self) -> dict[str, Any]:
        """The report as plain data."""
        return {
            k: list(v) if isinstance(v, tuple) else v for k, v in vars(self).items()
        }


Group = tuple[list[int], list[list[tuple[int, int]]], dict[str, Any]]


def _week_groups(
    days: list[tuple[int, int]], breaks: list[int], mode: str
) -> list[Group]:
    """(old stages, hours of each block, stage fields) of every new stage.

    *days* = ``(old stage index, offset of the day's first block)`` of
    every day of the week (offset 0 with one stage per day; 0, 24, ...
    on a one-stage week).
    """
    cells = day_cells(breaks)[1]
    if mode == "days":
        return [([s], [[(s, o + h) for h in c] for c in cells], {}) for s, o in days]
    stages = sorted({s for s, _ in days})
    return [
        (
            stages,
            [[(s, o + h) for s, o in days for h in c] for c in cells],
            {"_days": len(days)},
        )
    ]


def _given_groups(days: list[tuple[int, int]], week: WeekBlocks) -> list[Group]:
    """One stage for the week on the hour groups of *week*."""
    groups = week.groups or []
    if sorted(h for g in groups for h in g) != list(range(24 * len(days))):
        raise ValueError("the week blocks of the case do not cover its week")
    fields: dict[str, Any] = {"_days": len(days)}
    if week.start_hour:
        fields["start_hour"] = week.start_hour
    cells = [[(days[h // 24][0], days[h // 24][1] + h % 24) for h in g] for g in groups]
    return [(sorted({s for s, _ in days}), cells, fields)]


def _workday_holiday_groups(
    week: list[int],
    types: Sequence[str],
    grids: tuple[list[int], list[int]],
    group: int,
) -> list[Group]:
    """Working-day then holiday typical day of the week stages."""
    kinds = {
        DAY_WORKDAY: [s for s in week if types[s] == DAY_WORKDAY],
        DAY_HOLIDAY: [s for s in week if types[s] != DAY_WORKDAY],
    }
    out: list[Group] = []
    for (kind, days), breaks in zip(kinds.items(), grids, strict=True):
        if not days:
            continue
        start, cells = day_cells(breaks)
        fields: dict[str, Any] = {
            "day_type": kind,
            "period_hours": 24.0,
            "cycle_group": group,
            "cycle_weight": float(len(days)),
        }
        if start:
            fields["start_hour"] = float(start)
        out.append((days, [[(s, h) for s in days for h in c] for c in cells], fields))
    return out


def _hours_of_day(src_dir: Path, sim: dict[str, Any]) -> dict[int, set[int]]:
    """Hours of day (1..24) of every block, from the block-hour map file."""
    name = sim.get("block_hour_map")
    path = src_dir / f"{name}.parquet" if isinstance(name, str) else None
    if path is None or not path.exists():
        return {}
    df = pq.read_table(path, columns=["hour", "block"]).to_pandas()
    return {int(b): set(g) for b, g in df.groupby("block")["hour"]}


def make_block_map(  # pylint: disable=too-many-arguments,too-many-locals
    sim: dict[str, Any],
    breaks: list[int],
    mode: str = "typical_day",
    hour_of: dict[int, set[int]] | None = None,
    *,
    types: Sequence[str] | None = None,
    day_grids: tuple[list[int], list[int]] | None = None,
    week_blocks: WeekBlocks | None = None,
) -> BlockMap:
    """Group the hourly blocks of the stages of phase 0 by *breaks*.

    *hour_of* (old block uid -> hours of day 1..24 it covers) tells the
    later typical-day stages, which are joined on the same *breaks*.
    ``workday_holiday`` needs the day *types* of the week stages
    (:mod:`gtopt_daily.day_types`) and the *day_grids* (working day,
    holiday) of the two typical days.  *week_blocks* with groups: the
    blocks of the one-stage week, whatever their hours.
    """
    hours = hour_of or {}
    if mode not in WEEK_MODES:
        raise ValueError(f"week mode {mode!r} not in {WEEK_MODES}")
    phase0 = sim["phase_array"][0]
    if int(phase0.get("first_stage", 0)) != 0:
        raise ValueError("the week must be the first stages of the case")
    n_week = int(phase0["count_stage"])
    old_stages, old_blocks = sim["stage_array"], sim["block_array"]

    def block(s: int, k: int) -> dict[str, Any]:
        return old_blocks[int(old_stages[s]["first_block"]) + k]

    out = BlockMap(counts=[int(st["count_block"]) for st in old_stages])
    days: list[tuple[int, int]] = []
    for s in range(n_week):
        n = out.counts[s]
        if (
            not n
            or n % 24
            or any(float(block(s, k)["duration"]) != 1.0 for k in range(n))
        ):
            raise ValueError(
                f"stage {old_stages[s].get('name', s + 1)}: the week stages need "
                "whole days of hourly blocks (already coarse?)"
            )
        days += [(s, off) for off in range(0, n, 24)]
    if len(days) > n_week and mode != "typical_day":
        raise ValueError(
            f"week mode {mode!r} needs one stage per day (gtopt-daily build "
            "--phase0-stages day); a one-stage week coarsens with typical_day"
        )
    out.week_days = days
    out.day_blocks = [[int(block(s, o + h)["uid"]) for h in range(24)] for s, o in days]
    week = list(range(n_week))
    if mode == "workday_holiday":
        if types is None or len(types) < n_week:
            raise ValueError(
                "workday_holiday needs the dates of the week days (block-hour "
                "map with year/month/day, or uc_day_<YYYYMMDD> stage names)"
            )
        group = 1 + max(
            (int(st.get("cycle_group") or 0) for st in old_stages), default=0
        )
        grids = day_grids or (parse_day_grid("sscc_cne12"), parse_day_grid("sscc_cne"))
        layout = _workday_holiday_groups(week, types, grids, group)
    elif week_blocks is not None and week_blocks.groups is not None:
        layout = _given_groups(days, week_blocks)
    else:
        layout = _week_groups(days, breaks, mode)
    out.n_week, out.n_week_new = n_week, len(layout)
    for s in range(n_week, len(old_stages)):
        n = out.counts[s]
        if n == 24 and all(
            hours.get(int(block(s, k)["uid"])) == {k + 1} for k in range(n)
        ):
            layout += _week_groups([(s, 0)], breaks, "days")
        else:
            layout.append(([s], [[(s, k)] for k in range(n)], {}))
    for s, n in enumerate(out.counts):
        for k in range(n):
            out.block_stage[int(block(s, k)["uid"])] = s
    for idx, (joined, groups, fields) in enumerate(layout):
        first = old_stages[joined[0]]
        stage = {
            **first,
            "uid": len(out.stages) + 1,
            "first_block": len(out.blocks),
            "count_block": len(groups),
        }
        stage.pop("commitment_breaks", None)
        kind = fields.pop("day_type", None)
        if fields.pop("_days", len(joined)) > 1 or kind:
            stage.pop("chronological", None)
            stage["name"] = f"{kind or 'typical'}_{first.get('name', 'week')}"
        stage.update(fields)
        out.stages.append(stage)
        out.joined.append(joined)
        out.groups.append(groups)
        out.day_types.append(kind)
        week_end = idx == out.n_week_new - 1 and n_week > 0
        out.last_of.append(n_week - 1 if week_end else joined[-1])
        out.stage_of.update({int(old_stages[s]["uid"]): stage["uid"] for s in joined})
        for g in groups:
            uid = len(out.blocks) + 1
            cell = [block(s, k) for s, k in g]
            duration = sum(float(b["duration"]) for b in cell)
            out.blocks.append({**cell[0], "uid": uid, "duration": duration})
            out.members[uid] = [int(b["uid"]) for b in cell]
            for b in cell:
                out.new_of[int(b["uid"])] = uid
                out.duration[int(b["uid"])] = float(b["duration"])
    return out


def _map_stage(df: pd.DataFrame, bm: BlockMap) -> pd.Series:
    new = df["stage"].map(bm.stage_of)
    if new.isna().any():
        raise ValueError(f"unknown stages {sorted(df.loc[new.isna(), 'stage'])[:5]}")
    return new.astype(np.int64)


def coarsen_stage_frame(
    df: pd.DataFrame,
    bm: BlockMap,
    name: str,
    last_uid: dict[int, int] | None = None,
) -> pd.DataFrame:
    """Per-stage table of field *name* on the new stages.

    *last_uid* (new stage uid -> old stage uid, :meth:`BlockMap.last_uid`)
    picks the end-of-stage value; unset = the last old stage joined.
    """
    if df.empty:
        return df
    keys = [c for c in df.columns if c != "value"]
    how = "sum" if name in _SUM_FIELDS else "max" if name in _ANY_FIELDS else "last"
    tmp = df.assign(_new=_map_stage(df, bm))
    if how == "last" and last_uid:
        # the end-of-stage day of a new stage may lie outside its own days
        # (the week's last day closes the last typical day): add its rows
        extra = [
            df[df["stage"] == old].assign(_new=new)
            for new, old in last_uid.items()
            if bm.stage_of.get(old) != new
        ]
        tmp = pd.concat([tmp, *extra], ignore_index=True)
    is_end = tmp["stage"].to_numpy() == tmp["_new"].map(last_uid or {}).to_numpy()
    tmp = (
        tmp.assign(_end=is_end)
        .sort_values(["_end", "stage"], kind="stable")
        .assign(stage=lambda d: d["_new"])
        .drop(columns=["_end", "_new"])
    )
    out = tmp.groupby(keys, sort=True)["value"].agg(how).reset_index()
    return out[list(df.columns)].astype({"value": df["value"].dtype})


def coarsen_frame(
    df: pd.DataFrame, bm: BlockMap, *, status: bool = False
) -> tuple[pd.DataFrame, int]:
    """Duration-weighted block means of one long table; mixed status cells."""
    keys = [c for c in df.columns if c != "value"]
    new = df["block"].map(bm.new_of)
    if new.isna().any():
        bad = sorted(df.loc[new.isna(), "block"].unique().tolist())[:5]
        raise ValueError(f"unknown block uids {bad}")
    w = df["block"].map(bm.duration).to_numpy(float)
    tmp = df.assign(block=new.astype(np.int64), _w=w)
    if "stage" in keys:
        tmp["stage"] = _map_stage(df, bm)
    tmp["_wv"] = tmp["value"].to_numpy(float) * w
    agg = tmp.groupby(keys, sort=True)[["_wv", "_w"]].sum().reset_index()
    value = (agg["_wv"] / agg["_w"]).to_numpy(float)
    mixed = 0
    if status or pd.api.types.is_integer_dtype(df["value"]):
        rounded = np.rint(value)
        mixed = int((np.abs(rounded - value) > 1e-9).sum())
        value = rounded
    out = agg[keys].assign(value=value.astype(df["value"].dtype))
    return out[list(df.columns)], mixed


def _write(df: pd.DataFrame, schema: pa.Schema, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    table = pa.Table.from_pandas(df, schema=schema, preserve_index=False)
    pq.write_table(int32_table(table), dst, compression="zstd")


def _is_num(x: Any) -> bool:
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def _is_stage_block(value: Any, bm: BlockMap) -> bool:
    return (
        isinstance(value, list)
        and len(value) == len(bm.counts)
        and all(
            isinstance(row, list) and len(row) == n and all(_is_num(v) for v in row)
            for row, n in zip(value, bm.counts, strict=True)
        )
    )


def _join_stages(value: list[Any], bm: BlockMap, name: str) -> list[Any]:
    """One value per old stage -> one per new stage."""
    out = []
    for joined, last in zip(bm.joined, bm.last_of, strict=True):
        cell = [value[s] for s in joined]
        if name in _SUM_FIELDS:
            out.append(sum(cell))
        elif name in _ANY_FIELDS:
            out.append(max(cell))
        else:
            out.append(value[last])
    return out


def _coarsen_inline(
    value: Any, bm: BlockMap, rep: CoarsenReport, name: str = ""
) -> Any:
    """Inline lists of one element, recursively; *name* = the field."""
    if name == "periodic_bounds":  # one name per stage: refresh_auto_bounds
        return value
    if _is_stage_block(value, bm):
        rep.inline_lists += 1
        # the blocks of one group have the same duration
        return [
            [float(np.mean([value[s][k] for s, k in g])) for g in groups]
            for groups in bm.groups
        ]
    if isinstance(value, list):
        if len(value) == len(bm.counts) and not any(
            isinstance(v, (list, dict)) for v in value
        ):
            rep.inline_lists += 1
            return _join_stages(value, bm, name)
        if name == "cycle_close" and len(value) == bm.n_week > bm.n_week_new:
            # one entry per active stage of the week: its end-of-stage day
            return [value[bm.last_of[k]] for k in range(bm.n_week_new)]
        return [_coarsen_inline(v, bm, rep, name) for v in value]
    if isinstance(value, dict):
        return {k: _coarsen_inline(v, bm, rep, k) for k, v in value.items()}
    return value


def remap_block_ranges(
    text: str, bm: BlockMap, rep: CoarsenReport, *, exact: bool = True
) -> str:
    """Rewrite the ``stage in`` / ``block in`` ranges of *text*.

    A range that cuts a week block is an error, unless not *exact* (the
    statement is inactive and its hours do not matter).
    """

    def numbers(m: re.Match[str]) -> set[int]:
        """``7``, ``1..5`` and ``{1, 5..10}``."""
        out: set[int] = set()
        for a, b in re.findall(r"(\d+)(?:\s*\.\.\s*(\d+))?", m.group(1)):
            out.update(range(int(a), int(b or a) + 1))
        return out

    def sub_stage(m: re.Match[str]) -> str:
        wanted = numbers(m)
        if unknown := sorted(wanted - bm.stage_of.keys()):
            raise ValueError(f"unknown stages {unknown[:5]} in {m.group(0)!r}")
        new = sorted({bm.stage_of[s] for s in wanted})
        return "stage in {" + ", ".join(str(s) for s in new) + "}"

    def sub(m: re.Match[str]) -> str:
        wanted = numbers(m)
        if unknown := sorted(wanted - bm.new_of.keys()):
            raise ValueError(f"unknown blocks {unknown[:5]} in {m.group(0)!r}")
        new = sorted({bm.new_of[b] for b in wanted})
        if ".efin" in text and wanted == {max(b for d in bm.day_blocks for b in d)}:
            # the end of the week: the last block of its last stage, also
            # when that hour lies in another one (blocks that wrap midnight
            # or are not in clock order)
            stage = bm.stages[bm.n_week_new - 1]
            last = int(stage["first_block"]) + int(stage["count_block"])
            if set(bm.members[last]) != wanted:
                rep.end_rows_moved += 1
            return f"block in {{{last}}}"
        if exact and any(not wanted.issuperset(bm.members[b]) for b in new):
            one_end = len(wanted) == 1 and wanted == {bm.members[new[0]][-1]}
            if not (one_end and ".efin" in text):
                raise ValueError(
                    f"{m.group(0)[:80]!r} cuts a week block: choose week blocks "
                    "that start where the range does"
                )
            rep.end_rows_moved += 1
        return "block in {" + ", ".join(str(b) for b in new) + "}"

    return _STAGE_RX.sub(sub_stage, _RANGE_RX.sub(sub, text))


def _whole_blocks(stmt: str, name: str, bm: BlockMap, rep: CoarsenReport) -> str:
    """A limit by hour keeps the week blocks whose hours all have it.

    A block that joins hours with and without the limit has one mean flow or
    power, which the limit does not bound.  Without a whole block, or for a
    limit on the sum of a day, the row is made inactive.
    """
    m = _RANGE_RX.search(stmt)
    if m is None:
        return stmt
    wanted: set[int] = set()
    for a, b in re.findall(r"(\d+)(?:\s*\.\.\s*(\d+))?", m.group(1)):
        wanted.update(range(int(a), int(b or a) + 1))
    touched = {bm.new_of[b] for b in wanted if b in bm.new_of}
    whole = [b for b in sorted(touched) if wanted.issuperset(bm.members[b])]
    if "in day}" in stmt or not whole:
        rep.hour_rows_off.append(name)
        return re.sub(r"^constraint\b", "inactive constraint", stmt, flags=re.M)
    if len(whole) < len(touched):
        rep.hour_rows_cut.append(name)
        hours = ", ".join(str(h) for b in whole for h in sorted(bm.members[b]))
        return stmt[: m.start()] + f"block in {{{hours}}}" + stmt[m.end() :]
    return stmt


def _coarsen_pampl(text: str, bm: BlockMap, rep: CoarsenReport) -> str:
    """One PAMPL file: ranges per statement, ramp rows made inactive."""
    out = []
    by_hour = text.startswith(FILE_MARK)
    for stmt in re.split(r"(?<=;)", text):
        head = re.search(r"^(inactive\s+)?constraint\s+(\w+)", stmt, re.MULTILINE)
        ramp = bool(head and _PREV_RX.search(stmt))
        if head and ramp and not head.group(1):
            rep.ramp_rows_off.append(head.group(2))
            at = head.start()
            stmt = stmt[:at] + "inactive " + stmt[at:]
        exact = not ramp
        if head and by_hour and exact and not head.group(1):
            stmt = _whole_blocks(stmt, head.group(2), bm, rep)
            exact = head.group(2) not in rep.hour_rows_off
        out.append(remap_block_ranges(stmt, bm, rep, exact=exact))
    return "".join(out)


def _daily_limits(
    uc: dict[str, Any], days: list[int], rhs: pd.DataFrame, bm: BlockMap
) -> float:
    """Sum of the daily limits of a ``daily_sum`` row over *days*.

    *days* index :attr:`BlockMap.week_days`; the limit of a day is its rhs
    at the last block of the day that has a row.
    """
    if not isinstance(uc.get("rhs"), str):
        m = _LIMIT_RX.match(uc["expression"])
        return len(days) * float(m["rhs"]) if m else float("nan")
    day_of: dict[int, int] = {}
    for d in days:
        day_of.update(dict.fromkeys(bm.day_blocks[d], d))
    rows = rhs[rhs["uid"] == uc["uid"]]
    rows = rows.assign(_day=rows["block"].map(day_of)).dropna(subset=["_day"])
    last = rows.sort_values("block").groupby("_day")["value"].last()
    return float(last.sum()) if len(last) == len(days) else float("nan")


def _gas_day_group(name: str, tail: str, bm: BlockMap, groups: list[list[int]]) -> int:
    """Typical day of a gas-day row: the one holding most of its hours."""
    if len(groups) == 1:
        return 0
    m = _RANGE_RX.search(tail)
    if m is None:
        raise ValueError(f"{name}: a gas-day row needs a for(block in ...) range")
    nums = [int(x) for x in re.findall(r"\d+", m.group(1))]
    blocks = nums if m.group(1).startswith("{") else range(nums[0], nums[1] + 1)
    hours = [0] * len(groups)
    for b in blocks:
        s = bm.block_stage.get(int(b))
        for g, days in enumerate(groups):
            if s in days:
                hours[g] += 1
    if not any(hours):
        raise ValueError(f"{name}: its block range is outside the week")
    return int(np.argmax(hours))


def _weekly_budgets(
    system: dict[str, Any], rhs: pd.DataFrame, bm: BlockMap, rep: CoarsenReport
) -> None:
    """``daily_sum`` rows of the week -> one energy budget per week stage.

    One week stage (``typical_day``): one weekly budget per row.  Two
    typical days (``workday_holiday``): one budget per day type, named
    ``<name>_<day type>`` and active on its stage only.
    """
    n_days = bm.n_week
    groups = bm.joined[: bm.n_week_new]
    split = len(groups) > 1
    ucs = system.get("user_constraint_array", [])
    next_uid = 1 + max((int(u.get("uid", 0)) for u in ucs), default=0)
    out: list[dict[str, Any]] = []
    gas: dict[str, dict[str, Any]] = {}
    for uc in ucs:
        if not uc.get("daily_sum"):
            out.append(uc)
            continue
        if any(uc.get("active_stages", [0] * (n_days + 1))[n_days:]):
            raise ValueError(f"{uc['name']}: a daily budget outside the week")
        expr, _, tail = uc["expression"].partition(", for(")
        m = _LIMIT_RX.match(expr)
        budget = m is not None and uc.get("constraint_type") == "energy"
        if _START_RX.search(expr) or (uc.get("active") is False and not budget):
            off = {key: v for key, v in uc.items() if key != "daily_sum"}
            off["active"] = False
            out.append(off)
            if uc.get("active") is not False:
                rep.start_rows_off.append(str(uc["name"]))
            continue
        if m is None or uc.get("constraint_type") != "energy":
            raise ValueError(f"{uc['name']}: unsupported daily budget {expr[-60:]!r}")
        day = _GAS_DAY_RX.match(uc["name"])
        if bool(day) != bool(tail):
            raise ValueError(f"{uc['name']}: a daily budget on part of the week")
        if day:
            parts = [(_gas_day_group(uc["name"], tail, bm, groups), float(m["rhs"]))]
        else:
            parts = [
                (g, _daily_limits(uc, bm.week_day_indices(days), rhs, bm))
                for g, days in enumerate(groups)
            ]
        lhs = re.sub(r"\s+", " ", m["lhs"]).strip()
        for k, (g, limit) in enumerate(parts):
            if not np.isfinite(limit):
                raise ValueError(f"{uc['name']}: no limit for every day")
            name = f"{day[1]}Week{day[2]}" if day else uc["name"]
            if split:
                name = f"{name}_{bm.day_types[g]}"
            seen = gas.get(name)
            if seen is not None:
                if seen["lhs"] != lhs or seen["op"] != m["op"]:
                    raise ValueError(
                        f"{uc['name']}: the daily rows differ in their terms"
                    )
                seen["limit"] += limit
                continue
            new = {
                key: v
                for key, v in uc.items()
                if key not in ("daily_sum", "directive", "rhs")
            }
            new.update(name=name, scope="stage")
            new["description"] = (
                f"weekly budget = sum of the daily limits of {uc['name']}"
                + (f" ({bm.day_types[g]}s)" if split else "")
            )
            if k:
                new["uid"], next_uid = next_uid, next_uid + 1
            if split:
                new["active_stages"] = [
                    int(s in groups[g]) for s in range(len(bm.counts))
                ]
            gas[name] = {"uc": new, "lhs": lhs, "op": m["op"], "limit": limit}
            out.append(new)
    for name, item in gas.items():
        item["uc"]["expression"] = (
            f"sum{{b in stage}} dur[b] * ({item['lhs']}) {item['op']} {item['limit']!r}"
        )
        rep.weekly_budgets.append(name)
    system["user_constraint_array"] = out


def _coarsen_tables(tables: Sequence[dict[str, Any]], bm: BlockMap) -> None:
    """The ``per_stage`` lists of the operation tables on the new stages.

    A new stage takes the value of the old stage it ends with; it closes a
    month when any stage it joins does.
    """
    for table in tables:
        lists = table.get("per_stage", {})
        for name, values in lists.items():
            if name == MONTH_END_LIST:
                lists[name] = [max(values[s] for s in old) for old in bm.joined]
            else:
                lists[name] = [values[s] for s in bm.last_of]


def _coarsen_constraints(system: dict[str, Any], bm: BlockMap, rep: Any) -> None:
    for uc in system.get("user_constraint_array", []):
        expr = uc.get("expression")
        if not isinstance(expr, str):
            continue
        if _PREV_RX.search(expr):
            uc["active"] = False
            rep.ramp_rows_off.append(str(uc["name"]))
        uc["expression"] = remap_block_ranges(expr, bm, rep)


def _week_dates(src_dir: Path, sim: dict[str, Any]) -> list[date] | None:
    """Date of every phase-0 stage: block-hour map, else the stage names."""
    stages = sim["stage_array"][: int(sim["phase_array"][0]["count_stage"])]
    name = sim.get("block_hour_map")
    path = src_dir / f"{name}.parquet" if isinstance(name, str) else None
    if path is not None and path.exists():
        cols = set(pq.read_schema(path).names)
        if {"year", "month", "day", "block"} <= cols:
            df = pq.read_table(path, columns=["year", "month", "day", "block"])
            first = df.to_pandas().groupby("block").first()
            uids = [
                int(sim["block_array"][int(st["first_block"])]["uid"]) for st in stages
            ]
            if all(u in first.index for u in uids):
                rows = [first.loc[u] for u in uids]
                return [
                    date(int(r["year"]), int(r["month"]), int(r["day"])) for r in rows
                ]
    named = [_DATE_RX.search(str(st.get("name", ""))) for st in stages]
    if all(named):
        return [
            date(int(m[1][:4]), int(m[1][4:6]), int(m[1][6:]))
            for m in named
            if m is not None
        ]
    return None


def _week_day_types(
    src_dir: Path, data: dict[str, Any], opt: LayoutOptions
) -> DayTypes | None:
    """Day types of the phase-0 days: hourly demand, else the calendar."""
    opt.validate()
    sim = data["simulation"]
    dates = _week_dates(src_dir, sim)
    if dates is None:
        return None
    n_week = len(dates)
    first = int(sim["stage_array"][0]["first_block"])
    uids = [int(b["uid"]) for b in sim["block_array"][first : first + 24 * n_week]]
    in_dir = src_dir / str(data.get("options", {}).get("input_directory", "."))
    profiles = (
        day_profiles(uids, block_demand(in_dir, data["system"], uids))
        if opt.day_types == "demand"
        else None
    )
    hol = opt.holiday_names(dates[0], dates[-1])
    return classify_days(dates, profiles, hol, opt.day_types)


@dataclass
class WeekBlocks:
    """Blocks of the week: a daily grid, or the groups of the case."""

    breaks: list[int]
    #: hours of the week (0..167) of every block; None = *breaks*
    groups: list[list[int]] | None = None
    #: clock hour of the first block of a grid that wraps midnight
    start_hour: float | None = None
    #: working-day and holiday grids: the two typical days of the case
    day_grids: tuple[list[int], list[int]] | None = None


def week_blocks_of(
    src_dir: Path, spec: str | None, week_mode: str | None
) -> WeekBlocks:
    """Blocks of the week: *spec*, else the case's own, else ``2h``.

    A ``--layout months`` case records the blocks of its week (report
    ``month_blocks.week_groups``: the grid, PLP or PET blocks of the other
    phases); another *spec* is an error there.  An hourly case
    (``--month-grid 1h``) takes any: its typical days are joined too.
    """
    path = src_dir / "daily_build_report.json"
    rep = json.loads(path.read_text(encoding="utf-8")) if path.is_file() else {}
    own = rep.get("month_blocks")
    if own is None:
        return WeekBlocks(parse_breaks(spec or DEFAULT_BREAKS))
    grid = rep.get("month_grid")
    hourly = len(own["week_groups"]) == 24
    if spec is not None and hourly:
        return WeekBlocks(parse_breaks(spec))
    if spec is not None and (
        grid is None or parse_day_grid(spec) != parse_day_grid(grid)
    ):
        raise ValueError(
            f"week blocks {spec!r}: the case has the blocks "
            f"{grid or own['source']} in the next phases and the week uses the "
            "same (rebuild with another --month-blocks / --month-grid)"
        )
    grids = own.get("week_day_grids")
    if week_mode not in (None, "workday_holiday" if grids else "typical_day"):
        raise ValueError(
            f"week mode {week_mode!r}: the --layout months case has "
            + ("two typical days" if grids else "one stage")
            + " per phase"
        )
    if grids:
        work, free = (parse_day_grid(g) for g in grids)
        return WeekBlocks(work, day_grids=(work, free))
    breaks = parse_day_grid(grid) if grid else []
    return WeekBlocks(breaks, own["week_groups"], own.get("week_start_hour"))


def coarsen_case(  # pylint: disable=too-many-arguments,too-many-locals
    case_json: Path,
    out_dir: Path,
    breaks: str | None = None,
    *,
    week_mode: str | None = None,
    workday_grid: str = "sscc_cne12",
    holiday_grid: str = "sscc_cne",
    day_types: str = "demand",
    chile_holidays: bool = True,
    holidays: Collection[date] = (),
    name: str | None = None,
    force: bool = False,
) -> CoarsenReport:
    """Write the block version of the hourly daily case to *out_dir*."""
    src_dir = case_json.resolve().parent
    week = week_blocks_of(src_dir, breaks, week_mode)
    hours = week.breaks
    if week.day_grids is not None:
        week_mode, day_types = "workday_holiday", "calendar"
    elif week_mode is None:
        week_mode = WEEK_MODES[0]
    out_dir = Path(out_dir).resolve()
    if out_dir == src_dir or src_dir in out_dir.parents or out_dir in src_dir.parents:
        raise ValueError(f"{out_dir}: the output must be outside the hourly case")
    main = load_json(case_json)
    agreements = agreement_files(main, case_json)
    data = merge_system_files(main, case_json)
    sim = data["simulation"]
    typed = (
        _week_day_types(
            src_dir,
            data,
            LayoutOptions(
                day_types=day_types,
                chile_holidays=chile_holidays,
                holidays=tuple(holidays),
            ),
        )
        if week_mode == "workday_holiday"
        else None
    )
    bm = make_block_map(
        sim,
        hours,
        week_mode,
        _hours_of_day(src_dir, sim),
        types=typed.types if typed else None,
        day_grids=week.day_grids
        or (parse_day_grid(workday_grid), parse_day_grid(holiday_grid)),
        week_blocks=week,
    )
    if out_dir.exists() and any(out_dir.iterdir()):
        if not force:
            raise FileExistsError(f"{out_dir} exists and is not empty (use --force)")
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    n_new = sum(len(g) for g in bm.groups[: bm.n_week_new])
    rep = CoarsenReport(
        breaks=hours,
        week_mode=week_mode,
        week_blocks=(24 * len(bm.week_days), n_new),
        total_blocks=(len(sim["block_array"]), len(bm.blocks)),
        day_types=typed.to_json() if typed else {},
    )
    system = copy.deepcopy(data["system"])
    if week_mode != "days":
        rhs = src_dir / "UserConstraint" / "rhs.parquet"
        _weekly_budgets(
            system,
            pq.read_table(rhs).to_pandas() if rhs.exists() else pd.DataFrame(),
            bm,
            rep,
        )
    system = {k: _coarsen_inline(v, bm, rep, k) for k, v in system.items()}
    _coarsen_constraints(system, bm, rep)
    _coarsen_tables(system.get("operation_table_array", []), bm)
    new_sim = copy.deepcopy(sim)
    new_sim["block_array"] = bm.blocks
    new_sim["stage_array"] = bm.stages
    for ph in new_sim["phase_array"]:
        old = range(int(ph["first_stage"]), ph["first_stage"] + ph["count_stage"])
        hit = [k for k, joined in enumerate(bm.joined) if joined[0] in old]
        ph["first_stage"], ph["count_stage"] = hit[0], len(hit)

    last_uid = bm.last_uid(sim["stage_array"])
    by_hour: list[Path] = []
    for p in sorted(src_dir.rglob("*")):
        rel = p.relative_to(src_dir)
        if p.is_dir() or rel.parts[0] in _SKIP or p.name.endswith(".cred.json"):
            continue
        if p == case_json.resolve():
            continue
        dst = out_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if p.suffix == ".pampl":
            text = p.read_text(encoding="utf-8")
            if text.startswith(FILE_MARK) and p.with_suffix(".tampl").exists():
                shutil.copy2(p, dst)
                by_hour.append(dst)
                continue
            dst.write_text(_coarsen_pampl(text, bm, rep), encoding="utf-8")
            continue
        schema = pq.read_schema(p) if p.suffix == ".parquet" else None
        if schema is None or not {"block", "stage"} & set(schema.names):
            shutil.copy2(p, dst)
            continue
        df = pq.read_table(p).to_pandas()
        if "block" not in schema.names:
            df = coarsen_stage_frame(df, bm, p.stem, last_uid)
        elif "value" in schema.names:
            df, mixed = coarsen_frame(df, bm, status=p.stem in _STATUS_FIELDS)
            if mixed:
                rep.mixed_status[str(rel)] = mixed
        else:  # the block-hour map: one row per hour
            df["block"] = df["block"].map(bm.new_of)
        _write(df, schema, dst)
        rep.files += 1

    for file in by_hour:
        hour_map = pq.read_table(out_dir / f"{sim['block_hour_map']}.parquet")
        shutil.copy2(src_dir / f"{file.stem}.tampl", out_dir)
        rep.instructions += rewrite_instructions(
            system, new_sim, hour_map.to_pandas(), file
        )

    options = copy.deepcopy(data.get("options", {}))
    rep.periodic_storage = set_periodic_storage(options, bm.stages) or ""
    system["name"] = name or f"{system.get('name', case_json.stem)}_blocks"
    out = {**data, "options": options, "simulation": new_sim, "system": system}
    refresh_auto_bounds(out)
    json_path = out_dir / f"{system['name']}.json"
    split_agreements(system, agreements, out_dir)
    json_path.write_text(json.dumps(out, indent=1), encoding="utf-8")
    (out_dir / "coarsen_report.json").write_text(
        json.dumps(rep.to_json(), indent=1), encoding="utf-8"
    )
    return rep
