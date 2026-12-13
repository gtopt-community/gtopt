"""Readers for CEN PCP per-class CSV time-series.

Two file layouts cover everything in ``DATOS{date}.zip``:

* **Long format**: ``NAME, YEAR, MONTH, DAY, PERIOD, BAND, VALUE`` —
  used by ``Gen_*.csv`` and ``Hydro_*.csv``. ``BAND`` carries
  piecewise segments (heat-rate breakpoints, multi-step bid curves).
* **Wide format**: ``YEAR, MONTH, DAY, PERIOD, <obj1>, <obj2>, …`` —
  used by ``Nod_Load.csv``.  One column per object, one row per
  period.

``PERIOD`` is 1-based hour-of-day (1..24 for the PCP daily horizon).

This module returns ``dict[name -> list[float]]`` rather than pandas
DataFrames so the parsers stay zero-dep at import time and pylint
doesn't have to chase pandas's signature changes across versions.
The conversion functions are intentionally narrow — anything that
needs DataFrame-grade processing should consume the dict and build
its own frame downstream.
"""

from __future__ import annotations

import csv
import logging
from datetime import date, timedelta
from pathlib import Path
from typing import TextIO


logger = logging.getLogger(__name__)


# Canonical PCP horizon: 24 hourly periods (1..24).
DEFAULT_PERIODS = 24


class HorizonCoverageError(ValueError):
    """A dated Data File does not cover the conversion horizon."""


def bundle_start(bundle: object) -> date | None:
    """The horizon start date a bundle's CSVs are aligned on, or ``None``.

    :attr:`plexos_loader.PlexosBundle.horizon_start` (set by
    ``extract_case`` from the Horizon ``Date From``, or by
    ``--plexos-start-date``).  Test doubles without it read the legacy
    way (first date in the file = day 0).
    """
    start = getattr(bundle, "horizon_start", None)
    return start if isinstance(start, date) else None


def _row_date(row: dict[str, str | None]) -> date | None:
    """``date(YEAR, MONTH, DAY)`` of a CSV row, ``None`` when unparseable."""
    try:
        return date(
            int(row.get("YEAR") or ""),
            int(row.get("MONTH") or ""),
            int(row.get("DAY") or ""),
        )
    except (TypeError, ValueError):
        return None


class _DayAligner:
    """Maps a CSV row to its horizon day index.

    Without ``start`` (legacy) the first distinct ``(YEAR, MONTH, DAY)``
    seen is day 0, in file order.  With ``start`` the day index is the
    calendar distance to ``start`` (``day_offset`` days later), so a file
    that opens before the horizon (``Nod_Load.csv`` dated two days before
    a CEN PCP week) is not shifted.  Every date seen is recorded for
    :meth:`check_coverage`.
    """

    def __init__(self, start: date | None, day_offset: int) -> None:
        self.start = start
        self.day_offset = day_offset
        self.seen: dict[tuple[str, str, str], int] = {}
        self.dates: set[date] = set()

    def index(self, row: dict[str, str | None]) -> int | None:
        """Horizon day index of ``row`` (may be negative / past the end);
        ``None`` for a row whose date cannot be parsed (start mode)."""
        if self.start is None:
            key = (row.get("YEAR") or "", row.get("MONTH") or "", row.get("DAY") or "")
            if key not in self.seen:
                self.seen[key] = len(self.seen)
            return self.seen[key] - self.day_offset
        when = _row_date(row)
        if when is None:
            return None
        self.dates.add(when)
        return (when - self.start).days - self.day_offset

    def check_coverage(
        self, path: Path | str, n_days: int, *, carry_forward: bool
    ) -> list[int]:
        """Raise :class:`HorizonCoverageError` when a dated series misses
        part of the horizon.

        Only multi-date files are time series: a single-date file is a
        snapshot (``Gen_StartCost.csv`` dated the day before the horizon,
        ``Hydro_InitialVolume.csv``) whose value carries forward.  A
        time series read dense (``carry_forward`` False) must hold every
        horizon day; a carry-forward series (``Lin_MaxRating.csv``) must
        start on or before the first horizon day.

        A dense series that starts in time but skips days (``Gen_StartCost``
        2026-04-07 dated 04-07 and 04-10 only) follows the PLEXOS Data File
        rule, a dated value holds until the next date: the missing horizon
        day indices are returned (with a warning) for the caller to carry
        the previous day forward.
        """
        if self.start is None or not self.dates:
            return []
        first = self.start + timedelta(days=self.day_offset)
        last = first + timedelta(days=n_days - 1)
        name = Path(path).name
        if len(self.dates) == 1:
            only = next(iter(self.dates))
            if only > first:
                logger.warning(
                    "%s: single-date file dated %s, after the horizon start "
                    "%s: hours before it have no value",
                    name,
                    only,
                    first,
                )
            return []
        lo, hi = min(self.dates), max(self.dates)
        if lo > first:
            raise HorizonCoverageError(
                f"{name}: dated {lo}..{hi}, starts after the horizon "
                f"start {first} (horizon {first}..{last})"
            )
        if carry_forward:
            return []
        missing = [
            k for k in range(n_days) if first + timedelta(days=k) not in self.dates
        ]
        if missing:
            logger.warning(
                "%s: dated %s..%s skips %d horizon day(s) (first %s): each "
                "carries the previous dated day forward (PLEXOS Data File rule)",
                name,
                lo,
                hi,
                len(missing),
                first + timedelta(days=missing[0]),
            )
        return missing


def sniff_delimiter(fh: TextIO) -> str:
    """The field delimiter of an open CSV, from its header line.

    PLEXOS accepts ``;``- as well as ``,``-separated Data Files, and the
    CEN 2021 (PLEXOS 8.100) bundles ship ``Nod_Load.csv`` with ``;``
    (decimal point unchanged).  The header decides: more ``;`` than
    ``,`` means ``;``.  The stream position is restored.
    """
    pos = fh.tell()
    header = fh.readline()
    fh.seek(pos)
    return ";" if header.count(";") > header.count(",") else ","


def read_long(  # pylint: disable=too-many-locals,too-many-branches
    path: Path | str,
    *,
    band: int = 1,
    periods: int = DEFAULT_PERIODS,
    n_days: int = 1,
    day_offset: int = 0,
    fill_forward: bool = False,
    start: date | None = None,
) -> dict[str, list[float]]:
    """Parse a long-format CEN CSV into ``{name -> [v_t1, v_t2, …]}``.

    Args:
        path: CSV path (``Gen_Rating.csv``, ``Hydro_WaterFlows.csv``, …).
        band: Which BAND segment to return. Defaults to ``1`` (the
            first / primary segment); multi-band readers should call
            this once per band and merge.
        periods: Periods PER DAY (typically 24 for hourly CEN PCP).
        n_days: How many consecutive days to extract; same semantics as
            in :func:`read_wide`.  ``n_days = 1`` (default) keeps the
            legacy per-day behaviour.
        day_offset: 0-indexed offset of the first day to extract.
        fill_forward: If True, undefined slots (no row in the CSV)
            inherit the value of the last defined earlier slot.  This
            matches PLEXOS's "value carries forward until the next
            defined period" semantics — required for DLR (Dynamic
            Line Rating) sparse files like ``Lin_MaxRating.csv``
            that ship only the periods where the rating changes
            (e.g. periods 1, 7, 24 each day).  When False (default,
            legacy behaviour) undefined slots stay 0.0.
        start: Horizon start date (:func:`bundle_start`).  Rows are
            placed by their calendar distance to it, never by their
            order in the file; rows dated before it only seed a series
            (see below).  ``None`` keeps the legacy rule (first date in
            the file = day 0).

    Returns:
        Dict keyed by ``NAME``; values are lists of length
        ``periods * n_days``.

    With ``start``, a series with no row inside the horizon but rows
    before it (a snapshot dated the day before, e.g. ``Fuel_Price.csv``)
    takes its latest pre-horizon day on day 0; with ``fill_forward`` the
    latest pre-horizon row also seeds the leading undefined slots of a
    series (PLEXOS carry-forward).  A multi-date file that starts after
    the horizon start raises :class:`HorizonCoverageError`; one that skips
    horizon days carries the previous dated day over them.
    """
    out_len = periods * n_days
    out: dict[str, list[float]] = {}
    # Defined-slot bookkeeping for fill_forward: track which (name, slot)
    # actually had a row in the CSV so we can fill the gaps later.
    defined: dict[str, list[bool]] = {}
    # Latest pre-horizon day per name: (day index, {period: value}).
    seeds: dict[str, tuple[int, dict[int, float]]] = {}
    aligner = _DayAligner(start, day_offset)
    other_band_rows = 0
    with Path(path).open("r", encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh, delimiter=sniff_delimiter(fh))
        # CEN CSVs sometimes ship a BOM on the first header column.
        if reader.fieldnames:
            reader.fieldnames = [h.lstrip("\ufeff") for h in reader.fieldnames]
        for row in reader:
            try:
                row_band = int(row.get("BAND", "1") or "1")
            except ValueError:
                continue
            if row_band != band:
                other_band_rows += 1
                continue
            name = (row.get("NAME") or "").strip()
            if not name:
                continue
            try:
                period = int(row.get("PERIOD", "0") or "0")
                value = float(row.get("VALUE", "0") or "0")
            except ValueError:
                continue
            if period < 1 or period > periods:
                logger.debug("%s: skipping out-of-range period %d", path, period)
                continue
            day_idx = aligner.index(row)
            if day_idx is None or day_idx >= n_days:
                continue
            if day_idx < 0:
                if start is not None:
                    prev = seeds.get(name)
                    if prev is None or day_idx > prev[0]:
                        seeds[name] = (day_idx, {period: value})
                    elif day_idx == prev[0]:
                        prev[1][period] = value
                continue
            slot = day_idx * periods + (period - 1)
            series = out.setdefault(name, [0.0] * out_len)
            series[slot] = value
            if fill_forward:
                defined.setdefault(name, [False] * out_len)[slot] = True

    _warn_other_bands(path, band, other_band_rows)
    missing_days = aligner.check_coverage(path, n_days, carry_forward=fill_forward)
    # Series dated only before the horizon: with fill_forward the latest
    # row carries over the whole horizon; otherwise (a snapshot such as
    # ``Gen_StartCost.csv`` dated the day before) its latest day lands on
    # day 0, as the legacy reader did.
    lead: dict[str, float] = {}
    for name, (_day, by_period) in seeds.items():
        lead[name] = by_period[max(by_period)]
        if name in out:
            continue
        series = out[name] = [0.0] * out_len
        defined[name] = [False] * out_len
        if not fill_forward:
            for period, value in by_period.items():
                series[period - 1] = value
    for day in missing_days:
        lo_slot = day * periods
        for name, series in out.items():
            if day == 0:
                for period, value in seeds.get(name, (0, {}))[1].items():
                    series[period - 1] = value
            else:
                series[lo_slot : lo_slot + periods] = series[
                    lo_slot - periods : lo_slot
                ]
    if fill_forward:
        # Forward-fill: each undefined slot inherits the most recent
        # defined slot to its left.  Leading undefined slots take the
        # latest pre-horizon row (``start`` mode), else stay at 0.0.
        for name, series in out.items():
            flags = defined[name]
            seen_first = name in lead
            last_defined = lead.get(name, 0.0)
            for i in range(out_len):
                if flags[i]:
                    last_defined = series[i]
                    seen_first = True
                elif seen_first:
                    series[i] = last_defined
    return out


def _warn_other_bands(path: Path | str, band: int, count: int) -> None:
    """Warn that ``count`` rows of a BAND other than ``band`` were ignored."""
    if count:
        logger.warning(
            "%s: ignored %d row(s) of BAND != %d (only band %d is read; "
            "multi-band data is not converted)",
            Path(path).name,
            count,
            band,
            band,
        )


def read_long_stepped(
    path: Path | str,
    *,
    start: date | None,
    n_hours: int,
    periods: int = DEFAULT_PERIODS,
) -> dict[str, list[float]]:
    """Long-format Data File as an hourly step function from ``start``.

    PLEXOS applies a dated Data File value from its ``(date, PERIOD)``
    until the next row of the same ``NAME`` ("carries forward").  Each
    returned list has ``n_hours`` values: hour ``h`` (0-based) of the
    horizon takes the value of the LATEST row at or before
    ``(start + h // periods, h % periods + 1)``; hours before the first
    row take the first row.  Rows dated before ``start`` therefore only
    seed the opening value (CEN ships the day before the horizon first,
    e.g. ``Hydro_AntucoBounds.csv`` 2021-10-23 for a 2021-10-24 run), and
    intra-day ``PERIOD`` rows step within their day.  ``start=None``
    falls back to the first date in the file.
    """
    rows: dict[str, list[tuple[date, int, float]]] = {}
    with Path(path).open("r", encoding="utf-8-sig", newline="") as fh:
        reader = csv.DictReader(fh, delimiter=sniff_delimiter(fh))
        for row in reader:
            row = {(k or "").strip().upper(): v for k, v in row.items()}
            name = (row.get("NAME") or "").strip()
            if not name:
                continue
            try:
                when = date(int(row["YEAR"]), int(row["MONTH"]), int(row["DAY"]))
                period = int(row.get("PERIOD") or 1)
                value = float(row.get("VALUE") or "")
            except (KeyError, TypeError, ValueError):
                continue
            rows.setdefault(name, []).append((when, period, value))
    if not rows:
        return {}
    if start is None:
        start = min(r[0] for rs in rows.values() for r in rs)
    out: dict[str, list[float]] = {}
    for name, rs in rows.items():
        rs.sort(key=lambda r: (r[0], r[1]))
        vals: list[float] = []
        i = 0
        cur = rs[0][2]
        for h in range(n_hours):
            key = (start + timedelta(days=h // periods), h % periods + 1)
            while i < len(rs) and (rs[i][0], rs[i][1]) <= key:
                cur = rs[i][2]
                i += 1
            vals.append(cur)
        out[name] = vals
    return out


def read_wide(  # pylint: disable=too-many-locals,too-many-branches
    path: Path | str,
    *,
    periods: int = DEFAULT_PERIODS,
    band: int = 1,
    drop_zero_cols: bool = True,
    n_days: int = 1,
    day_offset: int = 0,
    start: date | None = None,
) -> dict[str, list[float]]:
    """Parse a wide-format CEN CSV into ``{column -> [v_t1, v_t2, …]}``.

    Args:
        path: CSV path (``Nod_Load.csv``, ``Lin_Units.csv``, …).
        periods: Periods PER DAY (typically 24 for hourly CEN PCP).
        band: When the CSV has a ``BAND`` meta column (e.g.
            ``Lin_Units.csv``), keep only rows matching this band index.
        drop_zero_cols: When True (default), columns that end up all-
            zero are dropped from the result.
        n_days: How many consecutive days to extract.  ``n_days = 1``
            (default) keeps the legacy day-1-only behavior; ``n_days = 7``
            concatenates a full PCP week into a 168-element profile per
            column.  Rows beyond ``day_offset + n_days`` are ignored.
        day_offset: 0-indexed offset of the first day to extract.
        start: Horizon start date (:func:`bundle_start`): rows are placed
            by their calendar distance to it, so ``Nod_Load.csv`` dated
            from two days before the horizon is not shifted.  Rows dated
            before it seed day 0 only when the file has no row inside
            the horizon (a pre-horizon snapshot).  ``None`` keeps the
            legacy rule: the FIRST distinct ``(YEAR, MONTH, DAY)`` in
            the CSV is day 0.

    Returns:
        Dict keyed by column name (bus / reservoir / line); values are
        lists of length ``periods * n_days``.

    The first four-or-five columns
    (``YEAR``, ``MONTH``, ``DAY``, ``PERIOD``, optional ``BAND``) are
    interpreted as metadata; everything else is a data column.  When
    ``n_days > 1`` the per-day rows are concatenated in calendar order
    (day-0 fills slots 0..periods-1, day-1 fills periods..2·periods-1,
    etc.).  A multi-date file that starts after the horizon start raises
    :class:`HorizonCoverageError` (``start`` mode); skipped horizon days
    carry the previous dated day.
    """
    out_len = periods * n_days
    out: dict[str, list[float]] = {}
    meta_cols = {"YEAR", "MONTH", "DAY", "PERIOD", "BAND"}
    aligner = _DayAligner(start, day_offset)
    other_band_rows = 0
    in_horizon = False
    # Latest pre-horizon day: its index and its ``(period, row)`` rows.
    seed_day: int | None = None
    seed_rows: list[tuple[int, dict[str, str | None]]] = []
    with Path(path).open("r", encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh, delimiter=sniff_delimiter(fh))
        if reader.fieldnames is None:
            return out
        # Strip BOM and identify data columns once.
        reader.fieldnames = [h.lstrip("\ufeff") for h in reader.fieldnames]
        has_band = "BAND" in reader.fieldnames
        data_cols = [h for h in reader.fieldnames if h not in meta_cols]
        for col in data_cols:
            out[col] = [0.0] * out_len

        def _store(slot: int, row: dict[str, str | None]) -> None:
            for col in data_cols:
                raw = row.get(col, "")
                if raw is None or raw == "":
                    continue
                try:
                    out[col][slot] = float(raw)
                except ValueError:
                    continue

        for row in reader:
            if has_band:
                try:
                    row_band = int(row.get("BAND", "1") or "1")
                except ValueError:
                    continue
                if row_band != band:
                    other_band_rows += 1
                    continue
            try:
                period = int(row.get("PERIOD", "0") or "0")
            except ValueError:
                continue
            if period < 1 or period > periods:
                continue
            day_idx = aligner.index(row)
            if day_idx is None or day_idx >= n_days:
                continue
            if day_idx < 0:
                if start is not None:
                    if seed_day is None or day_idx > seed_day:
                        seed_day, seed_rows = day_idx, []
                    if day_idx == seed_day:
                        seed_rows.append((period, row))
                continue
            in_horizon = True
            _store(day_idx * periods + (period - 1), row)
        if not in_horizon:
            for period, row in seed_rows:
                _store(period - 1, row)
        missing_days = aligner.check_coverage(path, n_days, carry_forward=False)
        for day in missing_days:
            if day == 0:
                if in_horizon:
                    for period, row in seed_rows:
                        _store(period - 1, row)
                continue
            lo_slot = day * periods
            for series in out.values():
                series[lo_slot : lo_slot + periods] = series[
                    lo_slot - periods : lo_slot
                ]
    _warn_other_bands(path, band, other_band_rows)
    if drop_zero_cols:
        return {k: v for k, v in out.items() if any(x != 0.0 for x in v)}
    return out


__all__ = [
    "DEFAULT_PERIODS",
    "HorizonCoverageError",
    "bundle_start",
    "read_long",
    "read_wide",
]


_DATE_COLS = ("YEAR", "MONTH", "DAY", "PERIOD")


def densify_dated_csv(
    src: Path | str,
    dst: Path | str,
    *,
    start: date,
    n_days: int,
    periods: int = DEFAULT_PERIODS,
) -> bool:
    """Rewrite a change-point Data File as a dense, horizon-aligned one.

    PLEXOS reads a dated Data File row as "this value from (date,
    period) on, until the next row of the same series".  The CEN 2021
    (PLEXOS 8.100) bundles rely on that: ``Gen_Rating.csv`` lists only
    the change points, and every file starts the day BEFORE the horizon.
    :func:`read_long` / :func:`read_wide` instead take the first date in
    the file as day 0 and leave missing periods at 0, which is right for
    the dense, horizon-aligned 2024+ files only.

    This writes ``dst`` with one row per series and horizon slot
    (``start`` .. ``start + n_days - 1``, periods ``1..periods``) holding
    the value in force at that slot (the last change point at or before
    it); a series with no change point yet at a slot has no row there.
    Rows are slot-major, so the first date in ``dst`` is ``start``.
    Series are keyed by ``NAME`` (long format) and ``BAND``; a wide
    file's rows are one series.  ``dst`` is ``,``-delimited whatever the
    source used.

    Returns ``False`` (and writes nothing) for a file without the
    ``YEAR, MONTH, DAY, PERIOD`` columns.
    """
    with Path(src).open("r", encoding="utf-8-sig", newline="") as fh:
        rows = [r for r in csv.reader(fh, delimiter=sniff_delimiter(fh)) if r]
    if not rows:
        return False
    head = [h.strip() for h in rows[0]]
    upper = [h.upper() for h in head]
    if not set(_DATE_COLS) <= set(upper):
        return False
    iy, im, iday, iper = (upper.index(c) for c in _DATE_COLS)
    key_idx = [upper.index(c) for c in ("NAME", "BAND") if c in upper]
    series: dict[tuple[str, ...], list[tuple[tuple[date, int], list[str]]]] = {}
    for row in rows[1:]:
        row = row + [""] * (len(head) - len(row))
        try:
            when = (date(int(row[iy]), int(row[im]), int(row[iday])), int(row[iper]))
        except ValueError:
            continue
        key = tuple(row[i].strip() for i in key_idx)
        series.setdefault(key, []).append((when, row))
    slots = [
        (start + timedelta(days=d), p)
        for d in range(n_days)
        for p in range(1, periods + 1)
    ]
    out: list[tuple[int, int, list[str]]] = []
    for order, points in enumerate(series.values()):
        points.sort(key=lambda t: t[0])  # stable: last duplicate wins
        j = -1
        for s, (day, period) in enumerate(slots):
            while j + 1 < len(points) and points[j + 1][0] <= (day, period):
                j += 1
            if j < 0:
                continue
            row = list(points[j][1])
            row[iy], row[im], row[iday] = str(day.year), str(day.month), str(day.day)
            row[iper] = str(period)
            out.append((s, order, row))
    out.sort(key=lambda t: (t[0], t[1]))
    with Path(dst).open("w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(head)
        writer.writerows(r for _s, _o, r in out)
    return True
