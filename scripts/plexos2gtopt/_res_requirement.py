# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CEN PCP reserve requirement Data Files (``Res_Requirement.csv``).

``Res_Requirement.csv`` is not a long ``NAME,YEAR,MONTH,DAY,PERIOD``
file: it is ``NAME,PATTERN,VALUE`` with PATTERN ``"<day type>,H<h>"``,
and ``Res_Timeslice.csv`` says which day type (``DO_1`` ... ``TR_2``)
governs each calendar day.  It feeds both the Reserve zones and the
``CSF/CTF_{Up,Down}MinProvision`` Constraints whose RHS Data File it is
(:class:`plexos2gtopt._rhs_period.RhsPeriodResolver`).
"""

from __future__ import annotations

import csv
import re
from datetime import date
from pathlib import Path


def res_requirement_names(path: Path) -> frozenset[str]:
    """Every ``NAME`` of a ``NAME,PATTERN,VALUE`` file (empty: other layout)."""
    with Path(path).open("r", encoding="utf-8-sig", newline="") as fh:
        reader = csv.DictReader(fh)
        if not reader.fieldnames or "PATTERN" not in [
            h.strip().upper() for h in reader.fieldnames
        ]:
            return frozenset()
        return frozenset((row.get("NAME") or "").strip() for row in reader) - {""}


def _parse_res_timeslice_csv(
    path: Path, n_days: int = 1, start: date | None = None
) -> list[str]:
    """Parse ``Res_Timeslice.csv`` → the active day-type slice per day.

    Layout: ``YEAR, MONTH, DAY, <slice_1>, <slice_2>, …`` with one row
    per calendar day.  Exactly one slice column carries the activation
    sentinel (``-1`` in CEN PCP; ``1`` is also accepted) marking the
    day-type pattern (``DO_1``/``LU_2``/``SA_2``/``TR_2`` — Domingo /
    Lunes / Sábado / Trabajo, variants 1-2) that governs that day's
    reserve requirements in :func:`_parse_res_requirement_csv`.

    Returns a list of ``n_days`` slice names (e.g.
    ``["TR_2", "TR_2", "TR_2", "SA_2", "DO_2", "LU_2", "TR_2"]``).  Days
    beyond the CSV (or with no active slice) get ``""`` so the caller
    falls back to its last-wins behaviour for those days.

    With ``start`` (the horizon start, :func:`plexos_csv.bundle_start`)
    each row lands on its calendar day, as the dated Data Files of bug 1;
    rows outside the horizon are ignored.  ``None`` keeps file order.
    """
    slices: list[str] = []
    dated: dict[int, str] = {}
    with Path(path).open("r", encoding="utf-8", newline="") as fh:
        reader = csv.reader(fh)
        header = next(reader, None)
        if header is None:
            return [""] * n_days
        slice_cols = header[3:]  # skip YEAR, MONTH, DAY
        for row in reader:
            active = ""
            for i, col in enumerate(slice_cols, start=3):
                if i < len(row) and row[i].strip() in ("-1", "1"):
                    active = col.strip()
                    break
            slices.append(active)
            if start is not None:
                try:
                    when = date(int(row[0]), int(row[1]), int(row[2]))
                except (ValueError, IndexError):
                    continue
                dated[(when - start).days] = active
    if start is not None:
        return [dated.get(d, "") for d in range(n_days)]
    # Pad / truncate to the LP horizon so each stage-day has a slice.
    if len(slices) < n_days:
        slices += [""] * (n_days - len(slices))
    return slices[:n_days]


def _parse_res_requirement_csv(
    path: Path,
    reserve_names: frozenset[str],
    n_days: int = 1,
    day_slices: list[str] | None = None,
) -> dict[str, list[float]]:
    """Parse ``Res_Requirement.csv``'s ``NAME, PATTERN, VALUE`` layout.

    Only rows whose ``NAME`` matches a known Reserve object are kept.
    PATTERN ``"<slice>,Hh"`` carries the day-type slice (``DO_1`` …
    ``TR_2``) and the hour ``Hh`` (1..24).

    When ``day_slices`` is supplied (from :func:`_parse_res_timeslice_csv`)
    the requirement is resolved **per calendar day**: day ``d`` uses the
    24-hour profile of ``day_slices[d]`` so weekdays / weekends / holidays
    get their distinct reserve targets.  Without it (legacy / no
    ``Res_Timeslice.csv``) the day-type field is ignored and the last-seen
    value per hour is replicated across all days.

    Returns ``{reserve_name -> (24*n_days)-element profile}`` matching the
    LP horizon; otherwise gtopt's ``FieldSched::optval`` reads past the
    array end (observed as ``2.83e+256`` lower bounds on
    ``reservezone_drequirement_*`` columns on the 7-day CEN PCP case).
    """

    hour_re = re.compile(r"H(\d+)")
    use_slices = bool(day_slices) and any(day_slices or [])
    # Per-reserve, per-(slice, hour) value table — only populated when we
    # have a timeslice mapping; otherwise we keep the flat last-wins path.
    by_slice: dict[str, dict[tuple[str, int], float]] = {}
    out: dict[str, list[float]] = {}
    with Path(path).open("r", encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        for row in reader:
            name = (row.get("NAME") or "").strip()
            if name not in reserve_names:
                continue
            pattern = row.get("PATTERN") or ""
            m = hour_re.search(pattern)
            if m is None:
                continue
            try:
                hour = int(m.group(1))
                value = float(row.get("VALUE") or 0.0)
            except ValueError:
                continue
            if hour < 1 or hour > 24:
                continue
            if use_slices:
                slc = pattern.split(",")[0].strip().strip('"')
                by_slice.setdefault(name, {})[(slc, hour)] = value
            else:
                series = out.setdefault(name, [0.0] * 24)
                series[hour - 1] = value

    if use_slices:
        assert day_slices is not None  # noqa: S101 - invariant / type narrowing
        for name, table in by_slice.items():
            profile: list[float] = []
            for d in range(n_days):
                slc = day_slices[d] if d < len(day_slices) else ""
                for hour in range(1, 25):
                    # Fall back to any slice's value for this hour when the
                    # active slice is missing (empty day or absent row).
                    val = table.get((slc, hour))
                    if val is None:
                        val = next((v for (s, h), v in table.items() if h == hour), 0.0)
                    profile.append(val)
            out[name] = profile
        return out

    if n_days > 1:
        for k, daily in out.items():
            out[k] = list(daily) * n_days
    return out


__all__ = [
    "_parse_res_requirement_csv",
    "_parse_res_timeslice_csv",
    "res_requirement_names",
]
