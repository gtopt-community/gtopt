# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS timeslice-pattern Data Files.

Some CEN PCP Data Files are not dated long files
(``NAME,YEAR,MONTH,DAY,PERIOD,VALUE``) but timeslice-pattern files: each
row carries a PLEXOS timeslice ``PATTERN`` and the value that applies
wherever the pattern matches.

* long: ``NAME,PATTERN,VALUE`` (``Res_Requirement.csv``,
  ``"LU_2,H7"`` = day type ``LU_2`` at hour 7);
* wide: ``[Year,]Pattern,<col_1>,<col_2>,...`` (``SSCC_Activation_BESS.csv``,
  ``ReserveUsageTxCompensation.csv``: ``H1-2`` = hours 1-2).

A pattern is a comma list of terms; terms of one kind are OR-ed, different
kinds AND-ed (PLEXOS rule).  A term is either a calendar term
(``M``/``H``/``W``/``D`` ranges, :func:`plexos_model.timeslice_matcher`) or
the name of a Timeslice object whose days come from a timeslice
definition file (``Res_Timeslice.csv``: ``YEAR,MONTH,DAY,<timeslice>...``,
``-1`` or ``1`` = the timeslice holds that day).  Definition files are
placed by calendar date against the horizon start (as the dated Data
Files).

Anything not understood raises :class:`PatternError`: an unknown term, or
an hour of the horizon that no row of a series covers.  A silent fallback
to a static value is what this module exists to prevent.
"""

from __future__ import annotations

import csv
import logging
from collections.abc import Callable, Iterable
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta
from pathlib import Path, PureWindowsPath
from typing import Any

from .plexos_model import timeslice_matcher

logger = logging.getLogger(__name__)

#: Columns of a wide pattern file that are not series.
_META = frozenset({"YEAR", "PATTERN", "BAND", "NAME", "VALUE"})

#: Default timeslice definition file of CEN PCP.
DEFAULT_TIMESLICE_FILES = ("Res_Timeslice.csv",)


class PatternError(ValueError):
    """A timeslice-pattern Data File the converter cannot resolve."""


@dataclass
class TimesliceCalendar:
    """Days on which each named Timeslice holds (``name -> dates``)."""

    days: dict[str, set[date]] = field(default_factory=dict)
    sources: tuple[str, ...] = ()

    def add_file(self, path: Path) -> None:
        """Read one ``YEAR,MONTH,DAY,<timeslice>...`` definition file."""
        with Path(path).open("r", encoding="utf-8-sig", newline="") as fh:
            reader = csv.reader(fh)
            header = [h.strip() for h in next(reader, [])]
            if [h.upper() for h in header[:3]] != ["YEAR", "MONTH", "DAY"]:
                raise PatternError(
                    f"{Path(path).name}: a timeslice definition file needs "
                    f"YEAR,MONTH,DAY first (got {header[:3]})"
                )
            names = header[3:]
            for name in names:
                self.days.setdefault(name, set())
            for row in reader:
                try:
                    when = date(int(row[0]), int(row[1]), int(row[2]))
                except (ValueError, IndexError):
                    continue
                for i, name in enumerate(names, start=3):
                    if i < len(row) and row[i].strip() in ("-1", "1"):
                        self.days[name].add(when)
        self.sources = (*self.sources, Path(path).name)

    def matcher(self, name: str) -> Callable[[datetime, int], bool] | None:
        """``f(day, period)`` of the named Timeslice (``None``: unknown)."""
        held = self.days.get(name)
        if held is None:
            return None
        return lambda day, _period: day.date() in held


def timeslice_files(db: Any) -> list[str]:
    """Data Files feeding ``Timeslice`` objects (their ``Include`` rows)."""
    if db is None:
        return []
    ts_cid = db.class_id("Timeslice")
    objs = db.object_by_id()
    files = data_file_names(db)
    child_of = {m.membership_id: m.child_object_id for m in db.memberships}
    out: list[str] = []
    for d in db.data_rows:
        tagged = [t for t in db.tag_for_data.get(d.data_id, []) if t in files]
        child = objs.get(child_of.get(d.membership_id, -1))
        if not tagged or child is None or child.class_id != ts_cid:
            continue
        for t in tagged:
            base = PureWindowsPath(files[t]).name
            if base not in out:
                out.append(base)
    return out


def data_file_names(db: Any) -> dict[int, str]:
    """``Data File object id -> filename`` of a PLEXOS DB."""
    df_cid = db.class_id("Data File")
    df_oids = {o.object_id for o in db.objects if o.class_id == df_cid}
    if not df_oids:
        return {}
    mem_child = {
        m.membership_id: m.child_object_id
        for m in db.memberships
        if m.child_object_id in df_oids
    }
    out: dict[int, str] = {}
    for d in db.data_rows:
        oid = mem_child.get(d.membership_id)
        text = db.text_for_data.get(d.data_id)
        if oid is not None and text:
            out.setdefault(oid, text)
    return out


def calendar_for(bundle: Any, db: Any = None) -> TimesliceCalendar:
    """The bundle's timeslice calendar (DB-referenced files, else defaults)."""
    cal = TimesliceCalendar()
    names = timeslice_files(db) or list(DEFAULT_TIMESLICE_FILES)
    for name in names:
        if bundle is not None and bundle.has(name):
            cal.add_file(bundle.csv(name))
    return cal


def pattern_matcher(
    pattern: str, calendar: TimesliceCalendar | None
) -> Callable[[datetime, int], bool]:
    """Compile ``pattern`` (named + calendar terms); :class:`PatternError`
    when a term is neither a known Timeslice nor a calendar term."""
    named: list[Callable[[datetime, int], bool]] = []
    rest: list[str] = []
    for raw in pattern.split(","):
        term = raw.strip().strip('"')
        if not term:
            continue
        m = calendar.matcher(term) if calendar is not None else None
        if m is not None:
            named.append(m)
        else:
            rest.append(term)
    cal_match = timeslice_matcher(",".join(rest)) if rest else None
    if rest and cal_match is None:
        raise PatternError(
            f"unresolved timeslice pattern {pattern!r}: term(s) {rest} are "
            "neither a Timeslice of "
            f"{calendar.sources if calendar is not None else ()} nor M/H/W/D"
        )

    def _match(day: datetime, period: int) -> bool:
        if named and not any(m(day, period) for m in named):
            return False
        return cal_match(day, period) if cal_match is not None else True

    return _match


def _rows(path: Path) -> tuple[list[str], list[dict[str, str]]]:
    with Path(path).open("r", encoding="utf-8-sig", newline="") as fh:
        reader = csv.DictReader(fh)
        header = [(h or "").strip() for h in (reader.fieldnames or [])]
        reader.fieldnames = header
        return header, list(reader)


def is_pattern_file(path: Path) -> bool:
    """True when the CSV has a ``PATTERN`` column."""
    with Path(path).open("r", encoding="utf-8-sig", newline="") as fh:
        first = fh.readline()
    return "PATTERN" in [c.strip().strip('"').upper() for c in first.split(",")]


def read_pattern_csv(  # pylint: disable=too-many-locals,too-many-branches
    path: Path,
    *,
    start: date,
    n_hours: int,
    calendar: TimesliceCalendar | None = None,
    names: Iterable[str] | None = None,
    periods: int = 24,
) -> dict[str, list[float]]:
    """Hourly series ``{name -> [v_1..v_n_hours]}`` of a pattern Data File.

    Rows are applied in file order (a later matching row wins); a
    ``Year`` column dates a row from that year on (latest year <= the hour's
    year wins, a 2025 row still holds in 2026).  ``names``
    keeps only those series.  Raises :class:`PatternError` on an
    unresolved pattern or on a horizon hour a series leaves uncovered.
    """
    header, rows = _rows(path)
    upper = {h.upper(): h for h in header}
    if "PATTERN" not in upper:
        raise PatternError(f"{Path(path).name}: no PATTERN column")
    pat_col = upper["PATTERN"]
    year_col = upper.get("YEAR")
    wanted = None if names is None else set(names)
    long_form = "NAME" in upper and "VALUE" in upper
    series_rows: dict[
        str, list[tuple[Callable[[datetime, int], bool], int | None, float]]
    ]
    series_rows = {}
    cache: dict[str, Callable[[datetime, int], bool]] = {}
    for row in rows:
        pattern = (row.get(pat_col) or "").strip()
        if not pattern:
            continue
        if pattern not in cache:
            try:
                cache[pattern] = pattern_matcher(pattern, calendar)
            except PatternError as exc:
                raise PatternError(f"{Path(path).name}: {exc}") from None
        year: int | None = None
        if year_col is not None and (row.get(year_col) or "").strip():
            year = int(float(row[year_col]))
        if long_form:
            cells = [(row.get(upper["NAME"]) or "", row.get(upper["VALUE"]) or "")]
        else:
            cells = [(h, row.get(h) or "") for h in header if h.upper() not in _META]
        for name, raw in cells:
            name = name.strip()
            if not name or (wanted is not None and name not in wanted):
                continue
            try:
                value = float(raw)
            except ValueError:
                continue
            series_rows.setdefault(name, []).append((cache[pattern], year, value))
    t0 = datetime(start.year, start.month, start.day)
    out: dict[str, list[float]] = {}
    for name, entries in series_rows.items():
        vals: list[float] = []
        missing: list[int] = []
        for h in range(n_hours):
            when = t0 + timedelta(hours=h)
            period = h % periods + 1
            val: float | None = None
            best = -1
            for match, year, value in entries:
                # A Year holds from that year on until a later Year row
                # (PLEXOS carry-forward): the latest year <= now wins, file
                # order within a year.  No Year column = always.
                key = 0 if year is None else year
                if best <= key <= when.year and match(when, period):
                    val, best = value, key
            if val is None:
                missing.append(h)
                val = 0.0
            vals.append(val)
        if missing:
            first = t0 + timedelta(hours=missing[0])
            raise PatternError(
                f"{Path(path).name}: series {name!r} has no pattern row for "
                f"{len(missing)} horizon hour(s), first {first:%Y-%m-%d} "
                f"H{missing[0] % periods + 1} (timeslice files "
                f"{calendar.sources if calendar is not None else ()})"
            )
        out[name] = vals
    logger.info(
        "%s: timeslice-pattern Data File, %d series x %d h (%s)",
        Path(path).name,
        len(out),
        n_hours,
        ", ".join(calendar.sources)
        if calendar and calendar.sources
        else "no timeslice file",
    )
    return out


__all__ = [
    "DEFAULT_TIMESLICE_FILES",
    "PatternError",
    "TimesliceCalendar",
    "calendar_for",
    "data_file_names",
    "is_pattern_file",
    "pattern_matcher",
    "read_pattern_csv",
    "timeslice_files",
]
