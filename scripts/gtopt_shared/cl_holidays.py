# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Chilean national public holidays (feriados legales).

The committed list ``gtopt_shared/data/cl_holidays.csv(.zst)`` (columns
``date, name, legal_basis``; sources in its ``#`` header) is what the
tools read (:func:`load_chile_holidays`).  :func:`chile_holiday_rules`
derives the same dates from the laws, and ``python -m
gtopt_shared.cl_holidays --write`` regenerates the file from them; a
holiday set by a one-off law (an election day, a special "interferiado")
can be added to the file by hand with its law in ``legal_basis``.

Rules (year by year):

* fixed: 1 Jan, 1 May, 21 May, 16 Jul, 15 Aug, 18 and 19 Sep, 1 Nov,
  8 Dec, 25 Dec (Ley 2.977 and the laws that changed it; 16 Jul Ley
  20.148);
* Good Friday and Holy Saturday, from the Gregorian Easter (Ley 2.977);
* 2 Jan when it is a Monday (Ley 20.983); 17 Sep when it is a Monday
  (Ley 20.215) or a Friday (Ley 20.983), 20 Sep when it is a Friday
  (Ley 20.215);
* 29 Jun (San Pedro y San Pablo) and 12 Oct (Encuentro de Dos Mundos):
  on a Tuesday, Wednesday or Thursday moved to the Monday of that week,
  on a Friday to the next Monday (Ley 19.668);
* Día Nacional de los Pueblos Indígenas: the day of the June (winter)
  solstice, Chile continental time UTC-4 (Ley 21.357, from 2021);
* 31 Oct (Iglesias Evangélicas y Protestantes, Ley 20.299): on a Tuesday
  moved to Friday 27 Oct, on a Wednesday to Friday 2 Nov (Ley 20.663).

Election days and other one-off holidays are not derived.
"""

from __future__ import annotations

import argparse
import csv
import io
import math
from collections.abc import Sequence
from datetime import date, datetime, timedelta
from functools import cache
from pathlib import Path

from gtopt_shared.committed_csv import open_csv_text, store_for_commit
from gtopt_shared.resources import package_data_path

#: Bundled list (``.csv.zst`` when committed; the reader resolves it).
DEFAULT_HOLIDAY_FILE: Path = package_data_path(
    "gtopt_shared", "data", "cl_holidays.csv"
)
#: Years the bundled list covers.
FIRST_YEAR, LAST_YEAR = 2024, 2035

HEADER = """\
# Chilean national public holidays (feriados legales), one row per day.
#
# date         YYYY-MM-DD
# name         holiday name (Spanish)
# legal_basis  law that sets the day / the rule that moves it
#
# Derived from the laws by gtopt_shared.cl_holidays.chile_holiday_rules
# (python -m gtopt_shared.cl_holidays --write); one-off holidays (election
# days, special laws) only when added by hand with their law.
#
# Sources (Biblioteca del Congreso Nacional, https://www.bcn.cl/leychile):
#   Ley 2.977 (feriados), Ley 19.668 (traslado al lunes), Ley 20.148
#   (Virgen del Carmen), Ley 20.215 (17 sep lunes, 20 sep viernes), Ley
#   20.983 (2 ene lunes, 17 sep viernes), Ley 20.299 y Ley 20.663 (Iglesias
#   Evangelicas), Ley 21.357 (Pueblos Indigenas, solsticio de invierno,
#   hora continental UTC-4; solstice by Meeus, Astronomical Algorithms
#   ch. 27); calendar summary https://www.feriados.cl
# Cross-check 2026-12-19: identical to the python-holidays package 0.111
# (Chile, public) for every year 2024-2035.
"""

_FIXED = (
    (1, 1, "Año Nuevo", "Ley 2.977"),
    (5, 1, "Día Nacional del Trabajo", "Ley 2.977"),
    (5, 21, "Día de las Glorias Navales", "Ley 2.977"),
    (7, 16, "Día de la Virgen del Carmen", "Ley 20.148"),
    (8, 15, "Asunción de la Virgen", "Ley 2.977"),
    (9, 18, "Independencia Nacional", "Ley 2.977"),
    (9, 19, "Día de las Glorias del Ejército", "Ley 2.977"),
    (11, 1, "Día de Todos los Santos", "Ley 2.977"),
    (12, 8, "Inmaculada Concepción", "Ley 2.977"),
    (12, 25, "Navidad", "Ley 2.977"),
)

# Meeus, Astronomical Algorithms (2nd ed.), ch. 27: June solstice.
_SOLSTICE_TERMS = (
    (485, 324.96, 1934.136),
    (203, 337.23, 32964.467),
    (199, 342.08, 20.186),
    (182, 27.85, 445267.112),
    (156, 73.14, 45036.886),
    (136, 171.52, 22518.443),
    (77, 222.54, 65928.934),
    (74, 296.72, 3034.906),
    (70, 243.58, 9037.513),
    (58, 119.81, 33718.147),
    (52, 297.17, 150.678),
    (50, 21.02, 2281.226),
    (45, 247.54, 29929.562),
    (44, 325.15, 31555.956),
    (29, 60.93, 4443.417),
    (18, 155.12, 67555.328),
    (17, 288.79, 4562.452),
    (16, 198.04, 62894.029),
    (14, 199.76, 31436.921),
    (12, 95.39, 14577.848),
    (12, 287.11, 31931.756),
    (12, 320.81, 34777.259),
    (9, 227.73, 1222.114),
    (8, 15.45, 16859.074),
)
#: TT - UTC [s] (about 69 s in the 2020s; the rule needs the date only).
_DELTA_T = 69.0
#: Chile continental time in June: UTC-4.
_CHILE_WINTER_UTC_OFFSET = timedelta(hours=-4)


def easter(year: int) -> date:
    """Gregorian Easter Sunday (anonymous Gregorian algorithm)."""
    a, b, c = year % 19, year // 100, year % 100
    d, e = divmod(b, 4)
    g = (8 * b + 13) // 25
    h = (19 * a + b - d - g + 15) % 30
    i, k = divmod(c, 4)
    l_ = (32 + 2 * e + 2 * i - h - k) % 7
    m = (a + 11 * h + 19 * l_) // 433
    month = (h + l_ - 7 * m + 90) // 25
    day = (h + l_ - 7 * m + 33 * month + 19) % 32
    return date(year, month, day)


def june_solstice_utc(year: int) -> datetime:
    """Instant of the June solstice, UTC (Meeus ch. 27, ~1 min)."""
    y = (year - 2000) / 1000.0
    jde0 = (
        2451716.56767
        + 365241.62603 * y
        + 0.00325 * y**2
        + 0.00888 * y**3
        - 0.00030 * y**4
    )
    t = (jde0 - 2451545.0) / 36525.0
    w = math.radians(35999.373 * t - 2.47)
    dlam = 1 + 0.0334 * math.cos(w) + 0.0007 * math.cos(2 * w)
    s = sum(a * math.cos(math.radians(b + c * t)) for a, b, c in _SOLSTICE_TERMS)
    jde = jde0 + 0.00001 * s / dlam
    # JD 2440587.5 = 1970-01-01 00:00 UTC
    return datetime(1970, 1, 1) + timedelta(days=jde - 2440587.5, seconds=-_DELTA_T)


def _moved_to_monday(d: date) -> date:
    """Ley 19.668: Tue-Thu -> Monday of that week, Friday -> next Monday."""
    wd = d.weekday()
    if 1 <= wd <= 3:
        return d - timedelta(days=wd)
    if wd == 4:
        return d + timedelta(days=3)
    return d


def chile_holiday_rules(year: int) -> list[tuple[date, str, str]]:
    """``(date, name, legal_basis)`` of the holidays of *year*, by date."""
    out = [(date(year, m, d), name, law) for m, d, name, law in _FIXED]
    e = easter(year)
    out += [
        (e - timedelta(days=2), "Viernes Santo", "Ley 2.977"),
        (e - timedelta(days=1), "Sábado Santo", "Ley 2.977"),
    ]
    if date(year, 1, 2).weekday() == 0:
        out.append((date(year, 1, 2), "Feriado (2 de enero)", "Ley 20.983"))
    sep17 = date(year, 9, 17).weekday()
    if sep17 in (0, 4):
        law = "Ley 20.215" if sep17 == 0 else "Ley 20.983"
        out.append((date(year, 9, 17), "Fiestas Patrias", law))
    if date(year, 9, 20).weekday() == 4:
        out.append((date(year, 9, 20), "Fiestas Patrias", "Ley 20.215"))
    for m, d, name in (
        (6, 29, "San Pedro y San Pablo"),
        (10, 12, "Encuentro de Dos Mundos"),
    ):
        day = date(year, m, d)
        moved = _moved_to_monday(day)
        law = "Ley 19.668" + (" (trasladado)" if moved != day else "")
        out.append((moved, name, law))
    if year >= 2021:
        local = june_solstice_utc(year) + _CHILE_WINTER_UTC_OFFSET
        out.append(
            (local.date(), "Día Nacional de los Pueblos Indígenas", "Ley 21.357")
        )
    oct31 = date(year, 10, 31)
    shift = {1: -4, 2: 2}.get(oct31.weekday(), 0)
    law = "Ley 20.299" + (", Ley 20.663 (trasladado)" if shift else "")
    out.append(
        (
            oct31 + timedelta(days=shift),
            "Día de las Iglesias Evangélicas y Protestantes",
            law,
        )
    )
    return sorted(out)


def write_holiday_file(
    path: Path = DEFAULT_HOLIDAY_FILE,
    years: Sequence[int] = range(FIRST_YEAR, LAST_YEAR + 1),
) -> Path:
    """Write the rule-derived list; returns the committed file."""
    buf = io.StringIO()
    buf.write(HEADER)
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(["date", "name", "legal_basis"])
    for y in years:
        for d, name, law in chile_holiday_rules(y):
            w.writerow([d.isoformat(), name, law])
    path.write_text(buf.getvalue(), encoding="utf-8")
    return store_for_commit(path)


@cache
def _load(path: str) -> dict[date, str]:
    with open_csv_text(path) as fh:
        rows = csv.DictReader(line for line in fh if not line.startswith("#"))
        return {date.fromisoformat(r["date"]): r["name"] for r in rows}


def load_chile_holidays(path: Path | str = DEFAULT_HOLIDAY_FILE) -> dict[date, str]:
    """Date -> name of the holidays in the committed list (cached)."""
    return dict(_load(str(path)))


def chile_holidays(
    first: date, last: date, path: Path | str = DEFAULT_HOLIDAY_FILE
) -> dict[date, str]:
    """Holidays in [*first*, *last*]; years outside the file from the rules."""
    listed = load_chile_holidays(path)
    years = {d.year for d in listed}
    out = {d: n for d, n in listed.items() if first <= d <= last}
    for y in range(first.year, last.year + 1):
        if y not in years:
            out.update(
                {d: n for d, n, _ in chile_holiday_rules(y) if first <= d <= last}
            )
    return dict(sorted(out.items()))


def main(argv: Sequence[str] | None = None) -> int:
    """``--write``: regenerate the committed list from the rules."""
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--write", action="store_true", help="rewrite the bundled list")
    p.add_argument("--path", type=Path, default=DEFAULT_HOLIDAY_FILE)
    args = p.parse_args(argv)
    if args.write:
        print(write_holiday_file(args.path))
        return 0
    for d, n in load_chile_holidays(args.path).items():
        print(d.isoformat(), n)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
