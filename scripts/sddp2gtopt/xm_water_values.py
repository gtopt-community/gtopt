"""Water values from an XM long-term SDDP results workbook (boundary cut).

XM (the Colombian system operator) publishes its long-term SDDP runs as
Excel workbooks (``LP_*.xlsm``) with, among others,

* sheet ``VALOR MARGINAL AGUA`` -- the per-reservoir marginal water value,
  one row per month (column ``ETAPA`` = first day of the month), one column
  per reservoir (``E<name>``), statistic ``Prom.`` (mean over the series);
* sheet ``Evo Embalses`` -- the per-reservoir final volume of each month
  (``A<name>``), fraction of the useful volume, ``Prom.`` and dispersion
  columns.

``sddp2gtopt --water-values-from <workbook>`` reads the month at the end of
the converted horizon and turns it into a single boundary cut on the
reservoir end volumes (see :func:`sddp2gtopt.sddp_case_writer.build_sddp_planning`).

Units.  The sheet header says ``kUSD/hm3``, but the values are the same
order for every reservoir, whatever its head: reservoirs whose cumulative
production factors differ by more than a factor of ten carry about the same
number, and it tracks XM's system marginal cost in USD/MWh.  A
genuine k$/hm3 value would scale with the head.  The default reading is
therefore ``usd_mwh`` (energy-equivalent water value, US$ constant at the
start of the simulation); ``kusd_hm3`` takes the label literally.

The workbook is read with openpyxl ``data_only`` / ``read_only``: macros are
never run and formulas are not evaluated.
"""

from __future__ import annotations

import datetime as _dt
import logging
import re
from dataclasses import dataclass, field
from pathlib import Path

logger = logging.getLogger(__name__)

WATER_VALUE_SHEET = "VALOR MARGINAL AGUA"
END_VOLUME_SHEET = "Evo Embalses"
WATER_VALUE_UNITS = ("usd_mwh", "kusd_hm3")

#: MWh produced by 1 hm3 through 1 MW/(m3/s) of production factor.
MWH_PER_HM3_PER_PF = 1.0e6 / 3600.0


@dataclass
class XmWaterValues:
    """One month of XM water values (and expected end volumes)."""

    year: int
    month: int
    units: str  # one of WATER_VALUE_UNITS
    #: normalised reservoir name -> water value (USD/MWh or kUSD/hm3)
    values: dict[str, float] = field(default_factory=dict)
    #: normalised reservoir name -> mean end volume, fraction of useful volume
    end_fraction: dict[str, float] = field(default_factory=dict)
    source: str = ""
    label: str = ""  # unit label printed in the workbook

    def lookup(self, table: dict[str, float], name: str) -> float | None:
        """Value of ``table`` for plant ``name`` (exact, else truncated name).

        PSR names are at most 12 characters and XM prefixes one letter, so
        ``EALTOANCHICA`` stands for plant ``ALTOANCHICAY``.
        """
        key = normalise_name(name)
        if key in table:
            return table[key]
        hits = [k for k in table if len(k) >= 8 and key.startswith(k)]
        return table[hits[0]] if len(hits) == 1 else None


def normalise_name(name: str) -> str:
    """Upper-case alphanumerics only (``LA TASAJERA`` == ``LA_TASAJERA``)."""
    return re.sub(r"[^0-9A-Z]", "", str(name).upper())


def horizon_end_month(
    start: tuple[int, int, int] | None,
    year: int,
    month: int,
    hours: float,
) -> tuple[int, int]:
    """``(year, month)`` of the last instant of a stage.

    A dated stage (weekly study) ends ``hours`` after its first day; an
    undated one is the calendar month ``(year, month)`` of a monthly study.
    """
    if start is None:
        return year, month
    end = _dt.datetime(*start) + _dt.timedelta(hours=hours) - _dt.timedelta(seconds=1)
    return end.year, end.month


def parse_month(text: str) -> tuple[int, int]:
    """``YYYY-MM`` -> ``(year, month)``."""
    m = re.fullmatch(r"\s*(\d{4})-(\d{1,2})\s*", text)
    if not m or not 1 <= int(m.group(2)) <= 12:
        raise ValueError(f"expected YYYY-MM, not {text!r}")
    return int(m.group(1)), int(m.group(2))


def _read_month_table(
    ws: object, prefix: str, year: int, month: int
) -> tuple[dict[str, float], str]:
    """``{normalised name: Prom. value}`` of the row of ``(year, month)``.

    The layout is XM's SDDP graph export: a title block, a row with the unit
    label, then the names row (``<prefix><name>``), the ``ETAPA`` row with
    the statistic of each column and one dated row per month.  Only the
    first ``Prom.`` column of each name is kept.
    """
    rows = ws.iter_rows(values_only=True)  # type: ignore[attr-defined]
    label = ""
    prev: tuple[object, ...] = ()
    names: tuple[object, ...] | None = None
    stats: tuple[object, ...] | None = None
    for row in rows:
        first = str(row[0]).strip() if row and row[0] is not None else ""
        if names is None:
            if first == "ETAPA":
                names, stats = prev, row
            else:
                for cell in row[1:3]:
                    text = str(cell).strip() if cell is not None else ""
                    if "/" in text or text == "%":
                        label = text
                prev = row
            continue
        when = row[0] if row else None
        if isinstance(when, _dt.datetime) and (when.year, when.month) == (year, month):
            out: dict[str, float] = {}
            for j, value in enumerate(row):
                if j == 0 or j >= len(names) or not isinstance(value, (int, float)):
                    continue
                stat = str(stats[j]).strip() if stats and j < len(stats) else ""
                raw = str(names[j]).strip() if names[j] is not None else ""
                if not stat.startswith("Prom") or not raw.startswith(prefix):
                    continue
                key = normalise_name(raw[len(prefix) :])
                out.setdefault(key, float(value))
            return out, label
    raise ValueError(f"no row for {year}-{month:02d} in sheet {ws.title!r}")  # type: ignore[attr-defined]


def read_xm_water_values(
    path: str | Path, year: int, month: int, units: str = "usd_mwh"
) -> XmWaterValues:
    """Read the XM water values (and end volumes) of one month."""
    if units not in WATER_VALUE_UNITS:
        raise ValueError(f"units must be one of {WATER_VALUE_UNITS}, not {units!r}")
    import openpyxl  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    path = Path(path)
    wb = openpyxl.load_workbook(path, read_only=True, data_only=True, keep_vba=False)
    try:
        if WATER_VALUE_SHEET not in wb.sheetnames:
            raise ValueError(f"{path.name}: no sheet {WATER_VALUE_SHEET!r}")
        values, label = _read_month_table(wb[WATER_VALUE_SHEET], "E", year, month)
        end_fraction: dict[str, float] = {}
        if END_VOLUME_SHEET in wb.sheetnames:
            try:
                end_fraction, _ = _read_month_table(
                    wb[END_VOLUME_SHEET], "A", year, month
                )
            except ValueError as exc:
                logger.warning("%s: %s; cut linearised at eini", path.name, exc)
    finally:
        wb.close()
    if not values:
        raise ValueError(f"{path.name}: no water values for {year}-{month:02d}")
    logger.info(
        "XM water values %s, %d-%02d: %d reservoirs (label %r, read as %s), "
        "%d end volumes",
        path.name,
        year,
        month,
        len(values),
        label,
        units,
        len(end_fraction),
    )
    return XmWaterValues(
        year=year,
        month=month,
        units=units,
        values=values,
        end_fraction={k: min(1.0, max(0.0, v)) for k, v in end_fraction.items()},
        source=path.name,
        label=label,
    )
