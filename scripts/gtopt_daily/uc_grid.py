# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Coarser unit-commitment grid on the PCP week (``--uc-grid``).

The dispatch blocks of phase 0 stay hourly; only the commitment decisions
(status u, startup v, shutdown w) are taken per cell.  gtopt reads the
cell boundaries of a stage from ``Stage.commitment_breaks`` (hours of the
day, e.g. ``[0, 4, 8, 12, 16, 20]``; units with their own
``commitment_breaks`` / ``commitment_period`` keep them).  Phase 0 has one
stage per day, so the grid is set day by day.

Spec: comma-separated ``<grid>:<n>d`` items in day order, the last one may
be ``<grid>:rest``.  ``<grid>`` is ``<p>h`` (cells of *p* hours, *p*
divides 24; ``1h`` writes no breaks = one commitment per block, the
default) or a named grid of :data:`NAMED_GRIDS`.  Example:
``1h:2d,2h:1d,cne:rest`` = hourly on days 1-2, 2-hour cells on day 3, the
CNE supply-tender blocks on days 4-7.

``cne``: the hourly blocks of the CNE supply tenders (Licitacion de
Suministro, bases 2023/01, 2025/01 and 2026/01, https://www.cne.cl):
A 23:00-07:59, B 08:00-17:59, C 18:00-22:59.  Block A wraps around
midnight, but a PCP day is one stage and gtopt joins the two pieces of a
wrapping cell only on cyclic stages; between stages the status always
carries a start / stop transition.  The grid is therefore written with A
split at midnight, ``[0, 8, 18, 23]`` (cells 00-08, 08-18, 18-23, 23-24):
one more status per unit and day than the 3 CNE blocks.

``cne5``: the CNE blocks with A and B split in two -- A1 23:00-02:59
(night trough), A2 03:00-07:59 (pre-dawn ramp), B1 08:00-12:59 (morning
solar ramp-up), B2 13:00-17:59 (afternoon down-ramp), C 18:00-22:59
(evening peak); 5 cells of 4-5 h, written ``[0, 3, 8, 13, 18, 23]`` (A1
split at midnight as above: 6 statuses per unit and day).

``sscc_cne``: the SSCC + CNE commitment grid, 9 cells 23-02, 02-07,
07-08, 08-10, 10-16, 16-18, 18-19, 19-22, 22-23, written in the
**wrapping** form ``[2, 7, 8, 10, 16, 18, 19, 22, 23]``: the first break
is not 0, so the cell 23-02 straddles midnight (gtopt places a cell
boundary at every break, so on a day stage starting at midnight the
cell 23-02 is cut at 00:00 anyway: 10 statuses per unit and day).  On a
circular typical day that starts at 23:00 (``Stage.start_hour = 23``)
the 9 cells are whole.  The holiday typical day of the daily case
(``--week2-blocks workday_holiday``) uses it as its 9 load blocks.

``sscc_cne12``: ``sscc_cne`` split at midnight (00-02) and refined by
the ``cne5`` breaks 03 (end of A1) and 13 (B1 / B2): 12 cells
``[0, 2, 3, 7, 8, 10, 13, 16, 18, 19, 22, 23]`` of 2, 1, 4, 1, 2, 3, 3,
2, 1, 3, 1, 1 h.  Every ``sscc_cne``, ``cne`` and ``cne5`` break is one
of its breaks.  The working-day typical day of the daily case uses it as
its 12 load blocks.

``--phase0-stages week`` (phase 0 = ONE stage): ``Stage.commitment_breaks``
is a daily pattern repeated over the stage, so a grid that changes from
day to day is written as ``Block.commitment_cell`` labels instead (one
label per hourly block; consecutive blocks with the same label share the
status).  Nothing cuts the week at midnight any more: with
``--uc-grid-midnight merge`` (the default) the last cell of a day and the
first cell of the next day are ONE cell when both days use the same grid
and midnight is not one of its breaks (``sscc_cne``: 23-02 is one cell, one
status per unit saved at every day boundary of the coarse part; ``cne``
and ``cne5`` have a break at 0 and keep it).  ``split`` cuts every cell at
midnight, the cells of the day layout.  The hourly days stay hourly.
"""

from __future__ import annotations

import re
from collections.abc import Sequence
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow.parquet as pq

#: Named daily grids (``Stage.commitment_breaks`` as written; see the
#: module doc for the midnight split of the CNE block A).
NAMED_GRIDS: dict[str, list[float]] = {
    # CNE blocks A 23-08 (split at 00), B 08-18, C 18-23
    "cne": [0.0, 8.0, 18.0, 23.0],
    # A and B split: A1 23-03 (split at 00), A2 03-08, B1 08-13, B2 13-18,
    # C 18-23
    "cne5": [0.0, 3.0, 8.0, 13.0, 18.0, 23.0],
    # SSCC + CNE cells, wrapping form: 23-02, 02-07, ..., 22-23 (9 cells)
    "sscc_cne": [2.0, 7.0, 8.0, 10.0, 16.0, 18.0, 19.0, 22.0, 23.0],
    # sscc_cne split at 00 plus the cne5 breaks 03 and 13 (12 cells)
    "sscc_cne12": [
        0.0,
        2.0,
        3.0,
        7.0,
        8.0,
        10.0,
        13.0,
        16.0,
        18.0,
        19.0,
        22.0,
        23.0,
    ],
}

_ITEM_RX = re.compile(
    r"^\s*(?P<g>\d+h|[a-z][a-z0-9_]*)\s*:\s*(?:(?P<n>\d+)d|(?P<rest>rest))\s*$"
)

#: Daily breaks of one day; ``None`` = hourly (no breaks).
DayBreaks = list[float] | None

#: Cells at midnight on a multi-day stage (``--uc-grid-midnight``).
MIDNIGHT_MODES = ("merge", "split")


def breaks_of(period: int) -> list[float]:
    """``Stage.commitment_breaks`` of a *period*-hour daily grid."""
    return [float(h) for h in range(0, 24, period)]


def _grid_breaks(token: str) -> DayBreaks:
    if token in NAMED_GRIDS:
        return list(NAMED_GRIDS[token])
    if not token.endswith("h") or not token[:-1].isdigit():
        raise ValueError(
            f"--uc-grid grid {token!r}: '<p>h' or one of {sorted(NAMED_GRIDS)}"
        )
    p = int(token[:-1])
    if p < 1 or 24 % p:
        raise ValueError(f"--uc-grid period {p} h must divide 24")
    return None if p == 1 else breaks_of(p)


def parse_uc_grid(spec: str, n_days: int) -> list[DayBreaks]:
    """``Stage.commitment_breaks`` of each of the *n_days* phase-0 days."""
    out: list[DayBreaks] = []
    items = [x for x in spec.split(",") if x.strip()]
    if not items:
        raise ValueError("empty --uc-grid")
    for k, item in enumerate(items):
        m = _ITEM_RX.match(item)
        if m is None:
            raise ValueError(
                f"--uc-grid item {item!r}: expected '<grid>:<n>d' or '<grid>:rest'"
            )
        brk = _grid_breaks(m.group("g"))
        if m.group("rest"):
            if k != len(items) - 1:
                raise ValueError("--uc-grid: 'rest' must be the last item")
            out += [brk] * max(0, n_days - len(out))
        else:
            out += [brk] * int(m.group("n"))
    if len(out) < n_days:
        out += [out[-1]] * (n_days - len(out))
    return [None if b is None else list(b) for b in out[:n_days]]


def cells_per_day(breaks: DayBreaks) -> int:
    """Commitment statuses per unit and day (a wrapping cell counts twice)."""
    return len(_cells(breaks))


def parse_day_grid(spec: str) -> list[int]:
    """Clock-hour breaks of a daily block grid.

    *spec* is a named grid of :data:`NAMED_GRIDS`, ``<p>h`` (cells of *p*
    hours) or the comma-separated start hours, e.g. ``0,6,8,13,18,23``.
    The breaks are whole hours in [0, 24), strictly increasing; a first
    break above 0 means the last cell wraps around midnight.
    """
    spec = spec.strip()
    if spec in NAMED_GRIDS:
        hours = [int(h) for h in NAMED_GRIDS[spec]]
    elif m := re.fullmatch(r"(\d+)h", spec):
        p = int(m.group(1))
        if p < 1 or 24 % p:
            raise ValueError(f"block length {p} h must divide 24")
        return [int(h) for h in breaks_of(p)]
    else:
        try:
            hours = [int(x) for x in spec.split(",")]
        except ValueError:
            raise ValueError(
                f"day blocks {spec!r}: '<p>h', one of {sorted(NAMED_GRIDS)} or "
                "the start hours, e.g. 0,6,8,13,18,23"
            ) from None
    if hours != sorted(set(hours)) or hours[0] < 0 or hours[-1] > 23:
        raise ValueError(f"day blocks {spec!r}: increasing hours from 0 to 23")
    return hours


def day_cells(breaks: Sequence[int]) -> tuple[int, list[list[int]]]:
    """``(start_hour, cells)`` of a circular typical day on *breaks*.

    Each cell lists its clock hours (0..23) in time order.  A grid with a
    break at 0 starts at midnight; a wrapping grid (first break above 0)
    starts at its last break, so its first cell is the one that straddles
    midnight, e.g. ``sscc_cne`` -> start 23, first cell ``[23, 0, 1]``.
    """
    b = [int(h) for h in breaks]
    if not b or b != sorted(set(b)) or b[0] < 0 or b[-1] > 23:
        raise ValueError(f"day breaks {list(breaks)}: increasing hours in [0, 24)")
    start = 0 if b[0] == 0 else b[-1]
    order = [(start + k) % 24 for k in range(24)]
    cells: list[list[int]] = []
    for h in order:
        if h in b or not cells:
            cells.append([])
        cells[-1].append(h)
    return start, cells


def incompatible_breaks(
    commitment_breaks: Sequence[float], block_breaks: Sequence[int]
) -> list[float]:
    """Commitment breaks that do not fall on a block break (clock hours).

    A commitment cell boundary inside a load block would cut the block;
    every ``commitment_breaks`` entry (taken modulo 24) must be one of
    the *block_breaks*.
    """
    ok = {int(h) % 24 for h in block_breaks}
    return [
        float(c)
        for c in commitment_breaks
        if abs(float(c) - round(float(c))) > 1e-9 or int(round(float(c))) % 24 not in ok
    ]


def apply_uc_grid(stages: Sequence[dict[str, Any]], grid: Sequence[DayBreaks]) -> int:
    """Set ``commitment_breaks`` on the phase-0 stages; return stages changed."""
    n = 0
    for st, brk in zip(stages, grid, strict=False):
        if brk is not None:
            st["commitment_breaks"] = list(brk)
            n += 1
        else:
            st.pop("commitment_breaks", None)
    return n


def _cells(breaks: DayBreaks) -> list[tuple[int, int]]:
    if breaks is None:
        return [(h, h + 1) for h in range(24)]
    b = [int(x) for x in breaks]
    if b[0] != 0:  # wrapping first cell: hours [last, 24) + [0, first)
        b = [0, *b]
    return [(b[i], b[i + 1] if i + 1 < len(b) else 24) for i in range(len(b))]


def cell_labels(grid: Sequence[DayBreaks], merge_midnight: bool = False) -> list[int]:
    """Commitment cell (0, 1, ...) of every hour of the days of *grid*.

    A cell starts at every hour of an hourly day (``None``), at every
    break of a gridded day, and at midnight unless *merge_midnight* and
    the day before uses the same grid (the wrapping cell of ``sscc_cne``
    then runs 23-02 across the two days).  A change of grid always starts
    a cell.
    """
    labels: list[int] = []
    cell = -1
    for day, brk in enumerate(grid):
        hours = None if brk is None else {int(round(float(x))) % 24 for x in brk}
        same = day > 0 and brk is not None and grid[day - 1] == brk
        for h in range(24):
            start = (
                cell < 0
                or hours is None
                or h in hours
                or (h == 0 and not (merge_midnight and same))
            )
            if start:
                cell += 1
            labels.append(cell)
    return labels


def cell_runs(labels: Sequence[int]) -> list[tuple[int, int]]:
    """``(first hour, hours)`` of every cell of *labels*, in time order."""
    runs: list[tuple[int, int]] = []
    for h, lab in enumerate(labels):
        if h and lab == labels[h - 1]:
            runs[-1] = (runs[-1][0], runs[-1][1] + 1)
        else:
            runs.append((h, 1))
    return runs


def apply_uc_cells(blocks: Sequence[dict[str, Any]], labels: Sequence[int]) -> int:
    """``Block.commitment_cell`` (label + 1) on the first blocks; count set."""
    for blk, lab in zip(blocks, labels, strict=False):
        blk["commitment_cell"] = int(lab) + 1
    return min(len(blocks), len(labels))


def mixed_fixed_cells(
    path: Path,
    grid: Sequence[DayBreaks],
    n_hours: int,
    merge_midnight: bool = False,
) -> list[dict[str, Any]]:
    """Fixed commitments that change inside a coarse cell (phase 0).

    ``cell_hours`` are hours from midnight of ``day`` (a cell merged
    across midnight ends after 24, e.g. ``[23, 26]``).
    """
    if not path.exists():
        return []
    df = pq.read_table(path).to_pandas()
    df = df[df["block"] <= n_hours]
    runs = [r for r in cell_runs(cell_labels(grid, merge_midnight)) if r[1] > 1]
    out: list[dict[str, Any]] = []
    for uid, sub in df.groupby("uid"):
        vals = np.full(n_hours, np.nan)
        vals[sub["block"].to_numpy(int) - 1] = sub["value"].to_numpy(float)
        for lo, n in runs:
            cell = vals[lo : lo + n]
            cell = cell[np.isfinite(cell)]
            if cell.size > 1 and np.ptp(cell) > 0:
                a = lo % 24
                out.append(
                    {
                        "uid": int(uid),
                        "day": lo // 24 + 1,
                        "cell_hours": [a, a + n],
                        "values": cell.tolist(),
                    }
                )
    return out
