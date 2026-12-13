# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OSE2000 time: monthly stages, hydrological years, dates and year ranges.

* A **stage** is one calendar month.  The hydrological year starts in
  April: hydrological year ``2006`` runs from April 2006 to March 2007,
  and every year-indexed table (``...AñoIni`` / ``...AñoFin``) counts in
  hydrological years -- as labels (``2006``, when the ``...AñoFRlt`` flag
  is ``F``) or as indexes from the first year of the study (``1``, ``2``,
  when the flag is ``T``; without the flag, values below 1000 are
  indexes).
* **Dates** (``MesOct-2008``, ``SemNov01-*``, ``*``) open and close
  operation periods and maintenance windows.  A month counts as four
  weeks; a window covering some of the weeks of a stage gives that stage
  a fraction (``window_fraction``).  ``-*`` repeats the window every year.
* A stage has the blocks of ``EtaBloDatMen`` for its month: fractions of
  the month hours.
"""

from __future__ import annotations

import calendar as _cal
import re
from functools import lru_cache
from collections.abc import Mapping, Sequence
from dataclasses import dataclass

from ose2gtopt.reader import MONTHS, fold, num

__all__ = [
    "DateSpec",
    "Stage",
    "build_stages",
    "hydro_year",
    "in_year_range",
    "parse_date",
    "week_inside",
    "window_fraction",
]

_DATE_RE = re.compile(
    r"^(?P<kind>mes|sem)(?P<month>[a-z]{3})(?P<week>\d{1,2})?(?:-(?P<year>\d{4}|\*))?$"
)


def calendar_month(hm: int) -> int:
    """Calendar month (1..12) of hydrological month index ``hm`` (0 = April)."""
    return (hm + 3) % 12 + 1


def hydro_month(month: int) -> int:
    """Hydrological month index (0 = April) of calendar month 1..12."""
    return (month - 4) % 12


def hydro_year(year: int, month: int) -> int:
    """Hydrological-year label of a calendar (year, month)."""
    return year if month >= 4 else year - 1


@dataclass(frozen=True)
class Stage:
    """One monthly stage."""

    index: int  # 0-based position in the horizon
    year: int  # calendar year
    month: int  # calendar month 1..12
    hy_label: int  # hydrological year label
    hy_index: int  # hydrological year index, 1 = first year of the study

    @property
    def uid(self) -> int:
        """1-based stage uid."""
        return self.index + 1

    @property
    def hm(self) -> int:
        """Hydrological month index, 0 = April."""
        return hydro_month(self.month)

    @property
    def month_name(self) -> str:
        """Spanish month abbreviation (``abr``..``mar``)."""
        return MONTHS[self.hm]

    @property
    def hours(self) -> float:
        """Hours of the calendar month."""
        return 24.0 * _cal.monthrange(self.year, self.month)[1]


def build_stages(start: tuple[int, int], end: tuple[int, int]) -> list[Stage]:
    """Monthly stages from ``start`` to ``end`` (calendar (year, month)), inclusive."""
    first_label = hydro_year(*start)
    stages: list[Stage] = []
    year, month = start
    while (year, month) <= end:
        label = hydro_year(year, month)
        stages.append(
            Stage(
                index=len(stages),
                year=year,
                month=month,
                hy_label=label,
                hy_index=label - first_label + 1,
            )
        )
        month += 1
        if month > 12:
            month, year = 1, year + 1
    return stages


@dataclass(frozen=True)
class DateSpec:
    """A parsed OSE2000 date: month (and week) of a year or of every year."""

    hm: int  # hydrological month index
    week: int | None  # 1..4, None = whole month
    year: int | None  # calendar year, None = every year

    def key(self, *, end: bool) -> tuple[int, int, int]:
        """Absolute ordering key (hydro-year label, month, week)."""
        week = self.week if self.week is not None else (4 if end else 1)
        if self.year is None:
            raise ValueError("a recurring date has no absolute key")
        label = hydro_year(self.year, calendar_month(self.hm))
        return (label, self.hm, week)

    def pos(self, *, end: bool) -> tuple[int, int]:
        """Position inside a year (month, week)."""
        week = self.week if self.week is not None else (4 if end else 1)
        return (self.hm, week)


@lru_cache(maxsize=4096)
def parse_date(text: str | None) -> DateSpec | None:
    """Parse ``MesOct-2008`` / ``SemNov01-*`` / ``*`` (``None`` = open)."""
    if text is None:
        return None
    norm = fold(text).replace(" ", "")
    if norm in ("", "*"):
        return None
    match = _DATE_RE.match(norm)
    if match is None or match["month"] not in MONTHS:
        raise ValueError(f"unrecognised OSE2000 date {text!r}")
    week = int(match["week"]) if match["week"] else None
    if week is not None and not 1 <= week <= 4:
        raise ValueError(f"week out of range in {text!r}")
    year_text = match["year"]
    year = int(year_text) if year_text and year_text != "*" else None
    return DateSpec(hm=MONTHS.index(match["month"]), week=week, year=year)


def week_inside(
    ini: DateSpec | None, fin: DateSpec | None, stage: Stage, week: int
) -> bool:
    """Whether week ``week`` (1..4) of ``stage`` is inside ``[ini, fin]``.

    * both dates carry a year: one continuous period;
    * one side open (``*``): continuous from / until the dated side (a
      side without a year then repeats every year);
    * both sides have a month but at least one has no year
      (``SemOct01-*`` .. ``SemOct04-2007``): the month-week window
      (wrapping over the year end when needed) in every calendar year of
      the year range (``*`` = unbounded).
    """
    pos = (stage.hm, week)
    if ini is not None and fin is not None:
        if ini.year is not None and fin.year is not None:
            point = (stage.hy_label, stage.hm, week)
            return ini.key(end=False) <= point <= fin.key(end=True)
        if ini.year is not None and stage.year < ini.year:
            return False
        if fin.year is not None and stage.year > fin.year:
            return False
        lo, hi = ini.pos(end=False), fin.pos(end=True)
        return lo <= pos <= hi if lo <= hi else (pos >= lo or pos <= hi)
    point = (stage.hy_label, stage.hm, week)
    if ini is not None:
        if ini.year is None:
            return pos >= ini.pos(end=False)
        return point >= ini.key(end=False)
    if fin is not None:
        if fin.year is None:
            return pos <= fin.pos(end=True)
        return point <= fin.key(end=True)
    return True


def window_fraction(stage: Stage, ini: DateSpec | None, fin: DateSpec | None) -> float:
    """Share (0..1, in quarters) of the stage's four weeks inside ``[ini, fin]``."""
    return sum(week_inside(ini, fin, stage, w) for w in range(1, 5)) / 4.0


def in_year_range(
    row: Mapping[str, str], prefixes: Sequence[str], stage: Stage
) -> bool:
    """Whether ``stage`` is in the row's hydrological-year range.

    ``prefixes`` are the column stems tried in order, e.g. ``("DemInd",)``
    for ``DemIndAñoFRlt`` / ``DemIndAñoIni`` / ``DemIndAñoFin``; an empty
    stem also tries ``IAnoIni`` / ``IAnoFin``.
    """
    for prefix in prefixes:
        stem = fold(prefix)
        ini_key = next(
            (k for k in (f"{stem}anoini", f"{stem}ianoini") if k in row), None
        )
        fin_key = next(
            (k for k in (f"{stem}anofin", f"{stem}ianofin") if k in row), None
        )
        if ini_key is None and fin_key is None:
            continue
        rel_flag = row.get(f"{stem}anofrlt", "").strip().upper()
        lo = num(row.get(ini_key or "", ""))
        hi = num(row.get(fin_key or "", ""))

        for bound, is_lo in ((lo, True), (hi, False)):
            if bound is None:
                continue
            relative = rel_flag == "T" if rel_flag in ("T", "F") else bound < 1000
            ref = stage.hy_index if relative else stage.hy_label
            if is_lo and ref < bound:
                return False
            if not is_lo and ref > bound:
                return False
        return True
    return True
