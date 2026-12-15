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
}

_ITEM_RX = re.compile(
    r"^\s*(?P<g>\d+h|[a-z][a-z0-9_]*)\s*:\s*(?:(?P<n>\d+)d|(?P<rest>rest))\s*$"
)

#: Daily breaks of one day; ``None`` = hourly (no breaks).
DayBreaks = list[float] | None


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
    """Commitment statuses per unit and day."""
    return 24 if breaks is None else len(breaks)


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


def mixed_fixed_cells(
    path: Path, grid: Sequence[DayBreaks], n_hours: int
) -> list[dict[str, Any]]:
    """Fixed commitments that change inside a coarse cell (phase 0)."""
    if not path.exists():
        return []
    df = pq.read_table(path).to_pandas()
    df = df[df["block"] <= n_hours]
    out: list[dict[str, Any]] = []
    for uid, sub in df.groupby("uid"):
        vals = np.full(n_hours, np.nan)
        vals[sub["block"].to_numpy(int) - 1] = sub["value"].to_numpy(float)
        for day, brk in enumerate(grid):
            if brk is None:
                continue
            for a, b in _cells(brk):
                lo = day * 24 + a
                cell = vals[lo : day * 24 + b]
                cell = cell[np.isfinite(cell)]
                if cell.size > 1 and np.ptp(cell) > 0:
                    out.append(
                        {
                            "uid": int(uid),
                            "day": day + 1,
                            "cell_hours": [a, b],
                            "values": cell.tolist(),
                        }
                    )
    return out
