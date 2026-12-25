# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Contiguous blocks per month from the PET blocks (``--month-blocks pet``).

The PLP bases of CEN's transmission expansion proposal (PET 2027, Anexo
IV.1, published 2026-11-13, https://www.coordinador.cl) have 8 load blocks
per month, 4 of the day and 4 of the night, that are sets of similar
hours, not a stretch of the day: a battery cannot be cycled on them.  This
module keeps their structure, with cuts that change with the month, on
contiguous cells of the typical day: three periods of 4 blocks, 12 in all
(owner decision 2026-12-21; the counts are options).

1. Mode: every clock hour of a month takes the PET block it has on most
   days.  A tie goes to the block of the previous hour when it is among
   the tied ones, else to the lowest block number.  The hours where the
   mode changes are the first cuts.
2. Solar hours, sunrise to sunset: the hours whose solar output is above
   10 % of the month's peak (:data:`DAYLIGHT_SHARE`); within 1 h of the
   day half of the PET blocks in every month.  The start and the end of
   the plateau (above 90 %, :data:`PLATEAU_SHARE`) are always cuts: the
   morning ramp, the plateau and the afternoon ramp never share a block.
3. Peak, sunset to the end of the evening peak: the first hour after the
   evening maximum of the demand with less than 95 % of it
   (:data:`PEAK_SHARE`).  With a late sunset the period is extended to one
   hour per block (``extended`` in :class:`Periods`).
4. Night, the rest up to sunrise.  Midnight is one of its cuts, unless the
   peak ends there: every stage starts at 0 h like its dates and no block
   wraps.  The PET has the hour before midnight apart as well.
5. Too many cuts in a period: the adjacent pair whose join adds least to
   the squared deviation [MW^2] of solar, wind and net demand (demand -
   solar - wind) from the cell means is joined.  Too few: the cell and the
   hour whose split takes most of it away.  Ties go to the earliest hour.

The typical working day and holiday of ``--month-days workday_holiday``
(:func:`day_type_cells`) use steps 1 and 5 on the days of their type.

``data/pet_hours.csv.zst`` holds step 1 (year, month, day type, 24 modes)
and ``data/sen_month_profiles.csv.zst`` the hourly solar, wind and demand
of the 12 months (:mod:`gtopt_daily.month_shapes` on the CEN monthly PLP of
May 2026); the hourly map states no licence and is not shipped.
``data/pet_cuts.csv`` is the resulting table for 4 + 4 + 4.  A month outside
the PET takes the same calendar month of the nearest year (the earlier one
on a tie).  For another PET::

    python -m gtopt_daily.pet_cuts --hour-map indhor.csv.zst \\
        --profiles <case>/daily_build_report.json --workbook IPLP.xlsm --last-year 2031 -o DIR
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
from collections import Counter
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from datetime import date, datetime, timedelta
from functools import lru_cache
from pathlib import Path
from typing import Any

import numpy as np
import numpy.typing as npt

from gtopt_shared.cl_holidays import chile_holidays
from gtopt_shared.committed_csv import open_csv_text

FloatArray = npt.NDArray[np.float64]
#: (year, month) -> start hours of the blocks
Cuts = dict[tuple[int, int], tuple[int, ...]]

#: (year, month, day type) -> PET block of every clock hour
Modes = dict[tuple[int, int, str], list[int]]
#: calendar month -> hourly solar, wind and demand [MW]
Profiles = dict[int, dict[str, FloatArray]]

#: Blocks of the solar hours, of the evening peak and of the night.
PERIOD_CELLS = (4, 4, 4)
#: Share of the month's solar peak above which an hour is daylight, and
#: above which it belongs to the plateau.
DAYLIGHT_SHARE = 0.1
PLATEAU_SHARE = 0.9
#: The evening peak ends below this share of its maximum demand.
PEAK_SHARE = 0.95
#: Day types of the modes: every day, Mon-Fri, weekends and holidays.
DAY_KINDS = ("all", "workday", "holiday")
KINDS = ("solar", "wind", "demand")
#: Demand of the working days / holidays, when a workbook gave it.
DAY_TYPE_KINDS = ("demand_workday", "demand_holiday")

DATA_DIR = Path(__file__).parent / "data"
CUTS_FILE = "pet_cuts.csv"
HOURS_FILE = "pet_hours.csv"
PROFILES_FILE = "sen_month_profiles.csv"
_HOUR_COLS = tuple(f"h{k:02d}" for k in range(24))


def read_hour_map(path: Path) -> dict[datetime, int]:
    """``{start of the hour: block}`` of an ``indhor.csv`` (or ``.zst``).

    Columns ``Año, Mes, Día, Hora, Bloque`` by position (CEN writes the
    header in latin-1); hour 1..24 = hour ending.
    """
    out: dict[datetime, int] = {}
    with open_csv_text(path, encoding="latin-1") as fh:
        rows = csv.reader(fh)
        next(rows, None)
        for k, row in enumerate(rows, start=2):
            if not row:
                continue
            try:
                year, month, day, hour, block = (int(x) for x in row[:5])
                stamp = datetime(year, month, day) + timedelta(hours=hour - 1)
            except ValueError as exc:
                raise ValueError(f"{path}:{k}: not an hour map row: {exc}") from None
            out[stamp] = block
    if not out:
        raise ValueError(f"{path}: empty hour map")
    return out


def month_modes(hour_map: Mapping[datetime, int]) -> Modes:
    """Most frequent block at every clock hour, per month and day type."""
    days = [t.date() for t in hour_map]
    free = chile_holidays(min(days), max(days))
    count: dict[tuple[int, int, str], list[Counter[int]]] = {}
    for stamp, block in hour_map.items():
        off = stamp.weekday() >= 5 or stamp.date() in free
        for kind in ("all", "holiday" if off else "workday"):
            hours = count.setdefault(
                (stamp.year, stamp.month, kind), [Counter() for _ in range(24)]
            )
            hours[stamp.hour][block] += 1
    out: Modes = {}
    for key, hours in sorted(count.items()):
        if not all(hours):
            continue  # a month without some clock hour has no typical day
        modes: list[int] = []
        for c in hours:
            top = max(c.values())
            tied = sorted(b for b, n in c.items() if n == top)
            modes.append(modes[-1] if modes and modes[-1] in tied else tied[0])
        out[key] = modes
    return out


def _spread(series: FloatArray, start: int, end: int) -> float:
    """Squared deviation of every row of *series* from its mean on a cell."""
    cell = series[:, start:end]
    return float(((cell - cell.mean(axis=1, keepdims=True)) ** 2).sum())


def fit_cells(
    cuts: Iterable[int], span: tuple[int, int], n: int, keep: set[int], x: FloatArray
) -> list[int]:
    """Start hours of *n* cells of the hours *span*, from the first *cuts*.

    Joins the cheapest pairs (never at a cut of *keep*) or splits where
    it helps most, on the squared deviation of the rows of *x*.
    """
    first, end = span
    if not 1 + len(keep) <= n <= end - first:
        raise ValueError(f"{n} blocks do not fit hours {first}-{end} (cuts {keep})")
    starts = sorted({first, *keep, *(h for h in cuts if first < h < end)})
    while len(starts) != n:
        ends = [*starts[1:], end]
        cells = list(zip(starts, ends, strict=True))
        cost = [_spread(x, a, b) for a, b in cells]
        if len(starts) > n:
            join = [
                (_spread(x, starts[k - 1], ends[k]) - cost[k - 1] - cost[k], h)
                for k, h in enumerate(starts)
                if k and h not in keep
            ]
            starts.remove(min(join)[1])
            continue
        split = [
            (_spread(x, a, h) + _spread(x, h, b) - cost[k], h)
            for k, (a, b) in enumerate(cells)
            for h in range(a + 1, b)
        ]
        starts = sorted([*starts, min(split)[1]])
    return starts


def daylight(solar: FloatArray, share: float = DAYLIGHT_SHARE) -> tuple[int, int]:
    """First hour and end of the hours with output above *share* of the peak."""
    lit = np.flatnonzero(solar > share * solar.max())
    return int(lit[0]), int(lit[-1]) + 1


@dataclass(frozen=True)
class Periods:
    """Clock hours of the periods of a month."""

    sunrise: int
    sunset: int
    #: end of the evening peak (24 = midnight) and whether it was moved
    #: later to hold one hour per block
    peak_end: int
    extended: bool


def periods(profile: Mapping[str, FloatArray], n_peak: int) -> Periods:
    """Sunrise, sunset and end of the evening peak (steps 2 and 3)."""
    rise, dusk = daylight(profile["solar"])
    demand = profile["demand"]
    top = dusk + int(np.argmax(demand[dusk:]))
    low = np.flatnonzero(demand[top:] < PEAK_SHARE * demand[top])
    end = top + int(low[0]) if low.size else 24
    if dusk + n_peak > 24:
        raise ValueError(f"{n_peak} peak blocks do not fit between {dusk} and 24 h")
    return Periods(rise, dusk, max(end, dusk + n_peak), end < dusk + n_peak)


def period_cells(
    modes: Sequence[int],
    profile: Mapping[str, FloatArray],
    counts: Sequence[int] = PERIOD_CELLS,
) -> tuple[int, ...]:
    """Start hours of the solar, peak and night blocks (steps 2 to 5)."""
    n_sun, n_peak, n_night = counts
    solar, wind = profile["solar"], profile["wind"]
    x = np.vstack([solar, wind, profile["demand"] - solar - wind])
    changes = [h for h in range(1, 24) if modes[h] != modes[h - 1]]
    p = periods(profile, n_peak)
    full = {h for h in daylight(solar, PLATEAU_SHARE) if p.sunrise < h < p.sunset}
    # the night on a clock that runs on past midnight
    night = [*changes, *(h + 24 for h in changes)]
    midnight = {24} if p.peak_end < 24 else set()
    cells = (
        fit_cells(changes, (p.sunrise, p.sunset), n_sun, full, x)
        + fit_cells(changes, (p.sunset, p.peak_end), n_peak, set(), x)
        + fit_cells(
            night,
            (p.peak_end, 24 + p.sunrise),
            n_night,
            midnight,
            np.hstack([x, x]),
        )
    )
    return tuple(sorted(h % 24 for h in cells))


def day_type_cells(
    modes: Sequence[int], profile: Mapping[str, FloatArray], kind: str, n: int
) -> tuple[int, ...]:
    """*n* contiguous blocks of a working day or a holiday, from 0 h.

    Steps 1 and 5 on the days of that type and their demand; no periods.
    """
    solar, wind = profile["solar"], profile["wind"]
    demand = profile.get(f"demand_{kind}", profile["demand"])
    x = np.vstack([solar, wind, demand - solar - wind])
    changes = [h for h in range(1, 24) if modes[h] != modes[h - 1]]
    return tuple(fit_cells(changes, (0, 24), n, set(), x))


def nearest_month(
    months: Iterable[tuple[int, int]], year: int, month: int
) -> tuple[int, int]:
    """The same calendar month of the nearest year (earlier on a tie)."""
    years = [y for y, m in months if m == month]
    if not years:
        raise ValueError(f"no data for calendar month {month}")
    return min(years, key=lambda y: (abs(y - year), y)), month


def cuts_of(cuts: Mapping[tuple[int, int], tuple[int, ...]], t: datetime) -> str:
    """Daily grid spec (start hours) of the month of *t*."""
    return ",".join(str(h) for h in cuts[nearest_month(cuts, t.year, t.month)])


def read_report_profiles(report: Path) -> Profiles:
    """Hourly solar, wind and demand of the 12 months of a build report.

    A calendar month the report has more than once takes its first year.
    """
    data = json.loads(report.read_text(encoding="utf-8")).get("month_shapes") or {}
    out: Profiles = {}
    for kind in KINDS:
        for label, row in sorted(data.get(kind, {}).get("stages", {}).items()):
            name, _, stamp = label.rpartition("_")
            if name == "month":
                month = out.setdefault(int(stamp[4:6]), {})
                month.setdefault(kind, np.asarray(row["mw"], dtype=float).round())
    if len(out) != 12 or any(len(v) != len(KINDS) for v in out.values()):
        raise ValueError(
            f"{report}: no hourly shapes of the 12 months (--layout months build)"
        )
    return out


def derive_cuts(
    modes: Modes,
    profiles: Profiles,
    counts: Sequence[int] = PERIOD_CELLS,
) -> Cuts:
    """Cut table of every month of *modes*."""
    return {
        (y, m): period_cells(hours, profiles[m], counts)
        for (y, m, kind), hours in modes.items()
        if kind == "all"
    }


def _write(path: Path, head: Sequence[str], rows: Iterable[Sequence[Any]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as fh:
        out = csv.writer(fh, lineterminator="\n")
        out.writerow(head)
        out.writerows(rows)


def _rows(path: Path) -> list[dict[str, str]]:
    with open_csv_text(path) as fh:
        return list(csv.DictReader(fh))


def write_cuts(cuts: Cuts, path: Path) -> None:
    """Write ``year, month, starts`` (start hours separated by spaces)."""
    rows = [(y, m, " ".join(map(str, c))) for (y, m), c in sorted(cuts.items())]
    _write(path, ("year", "month", "starts"), rows)


def read_cuts(path: Path | None = None) -> Cuts:
    """Read a cut table (default: the packaged one, 4 + 4 + 4)."""
    table = path or DATA_DIR / CUTS_FILE
    out: Cuts = {}
    for row in _rows(table):
        try:
            hours = tuple(int(h) for h in row["starts"].split())
            key = (int(row["year"]), int(row["month"]))
        except (AttributeError, KeyError, TypeError, ValueError) as exc:
            raise ValueError(f"{table}: not a cut table: {exc!r}") from None
        if not hours or hours[0] or list(hours) != sorted(set(hours)) or hours[-1] > 23:
            raise ValueError(f"{table}: {key}: cuts {hours} not increasing from 0")
        out[key] = hours
    if {m for _, m in out} != set(range(1, 13)):
        raise ValueError(f"{table}: a cut table needs the 12 calendar months")
    return out


def write_modes(modes: Modes, path: Path) -> None:
    """Write ``year, month, day_type, h00 .. h23``."""
    head = ("year", "month", "day_type", *_HOUR_COLS)
    _write(path, head, [[*k, *v] for k, v in sorted(modes.items())])


def read_modes(path: Path | None = None) -> Modes:
    """Read the PET block of every clock hour (default: the packaged ones)."""
    return {
        (int(r["year"]), int(r["month"]), r["day_type"]): [
            int(r[h]) for h in _HOUR_COLS
        ]
        for r in _rows(path or DATA_DIR / HOURS_FILE)
    }


def write_profiles(profiles: Profiles, path: Path) -> None:
    """Write ``month, kind, h00 .. h23`` [MW]."""
    rows = [
        [m, k, *(int(v) for v in p[k])]
        for m, p in sorted(profiles.items())
        for k in (*KINDS, *DAY_TYPE_KINDS)
        if k in p
    ]
    _write(path, ("month", "kind", *_HOUR_COLS), rows)


def read_profiles(path: Path | None = None) -> Profiles:
    """Read the hourly profiles of the 12 months (default: the packaged)."""
    out: Profiles = {}
    for r in _rows(path or DATA_DIR / PROFILES_FILE):
        row = np.array([float(r[h]) for h in _HOUR_COLS])
        out.setdefault(int(r["month"]), {})[r["kind"]] = row
    return out


def packaged_cuts(counts: Sequence[int] = PERIOD_CELLS) -> Cuts:
    """The cut table for any *counts*, from the packaged modes and profiles."""
    if tuple(counts) == PERIOD_CELLS:
        return read_cuts()
    return derive_cuts(read_modes(), read_profiles(), counts)


@lru_cache(maxsize=None)
def day_type_cuts(kind: str, n: int) -> Cuts:
    """Cut table of *n* blocks for the days of *kind* (packaged data)."""
    profiles = read_profiles()
    return {
        (y, m): day_type_cells(hours, profiles[m], kind, n)
        for (y, m, k), hours in read_modes().items()
        if k == kind
    }


def add_day_types(profiles: Profiles, workbook: Path) -> None:
    """Demand of the working days and holidays of the PLP workbook [MW]."""
    # month_shapes needs calendar, which needs this module
    # pylint: disable-next=import-outside-toplevel,cyclic-import
    from gtopt_daily.month_shapes import read_demand_workbook

    book = read_demand_workbook(workbook)
    year = {
        m: y
        for y, m in sorted({(w[0].year, w[0].month) for w in book.weeks}, reverse=True)
    }
    for month, prof in profiles.items():
        if month not in year:
            continue
        first = date(year[month], month, 1)
        days = [first + timedelta(days=k) for k in range(31)]
        days = [d for d in days if d.month == month]
        free = chile_holidays(days[0], days[-1])
        for kind in ("workday", "holiday"):
            off = kind == "holiday"
            own = [d for d in days if (d.weekday() >= 5 or d in free) == off]
            load = book.typical_day(own)
            if load:
                prof[f"demand_{kind}"] = np.sum(list(load.values()), axis=0).round()


def parse_counts(text: str) -> tuple[int, int, int]:
    """``SOLAR,PEAK,NIGHT`` block counts, each >= 1."""
    try:
        sun, peak, night = (int(x) for x in text.split(","))
    except ValueError:
        raise ValueError(f"block counts {text!r}: SOLAR,PEAK,NIGHT") from None
    if min(sun, peak, night) < 1:
        raise ValueError(f"block counts {text!r}: each must be >= 1")
    return sun, peak, night


def main(argv: Sequence[str] | None = None) -> int:
    """Derive the three tables from an ``indhor`` hour map."""
    p = argparse.ArgumentParser(
        prog="python -m gtopt_daily.pet_cuts",
        description="contiguous blocks per month from a PLP-PET hour map",
    )
    p.add_argument(
        "--hour-map", type=Path, required=True, help="indhor.csv[.zst] of the PET case"
    )
    p.add_argument(
        "--profiles",
        type=Path,
        required=True,
        help="daily_build_report.json of a --layout months build (hourly shapes)",
    )
    p.add_argument(
        "--blocks",
        type=parse_counts,
        default=PERIOD_CELLS,
        metavar="SOLAR,PEAK,NIGHT",
        help="blocks of each period (default: 4,4,4)",
    )
    p.add_argument(
        "--workbook",
        type=Path,
        help="IPLP*.xlsm of the PLP: demand of working days and holidays, for "
        "the cuts of --month-days workday_holiday",
    )
    p.add_argument("--last-year", type=int, help="last year of the tables")
    p.add_argument(
        "-o", "--output-dir", type=Path, required=True, help="directory of the CSVs"
    )
    args = p.parse_args(argv)
    modes = month_modes(read_hour_map(args.hour_map))
    if args.last_year is not None:
        modes = {k: v for k, v in modes.items() if k[0] <= args.last_year}
    profiles = read_report_profiles(args.profiles)
    if args.workbook is not None:
        add_day_types(profiles, args.workbook)
    cuts = derive_cuts(modes, profiles, args.blocks)
    write_modes(modes, args.output_dir / HOURS_FILE)
    write_profiles(profiles, args.output_dir / PROFILES_FILE)
    write_cuts(cuts, args.output_dir / CUTS_FILE)
    print(f"{args.output_dir}: {len(cuts)} months")
    for m, row in sorted(profiles.items()):
        p_m = periods(row, args.blocks[1])
        late = " (extended)" if p_m.extended else ""
        print(
            f"month {m:2d}: sun {p_m.sunrise}-{p_m.sunset} h, peak to "
            f"{p_m.peak_end} h{late}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
