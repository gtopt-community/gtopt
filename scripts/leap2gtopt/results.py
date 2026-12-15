# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reader of LEAP results exports (Results View -> "Export to Excel").

LEAP writes one table per export, with four title lines and a pivot::

    Energy Demand Final Units
    Scenario: Esc RE, All Regions, All Fuels
    Branch: Demanda
    Units: Miles de millones Kilocalorie
    <blank>
    Branch      2017   2018   ...        <- dimension label + years
    Industria   63554  65483  ...
    ...
    Total       ...                       <- optional, skipped

The dimension of the rows (``Branch``, ``Fuel``, ``Region``, ``Scenario``
...) is the first header cell; the ``Scenario:`` line also carries the
filters of the other dimensions (``Fuel: Electricidad``).  Several such
tables may sit in one sheet (one below the other); every one is read.
"""

from __future__ import annotations

import logging
import re
from collections.abc import Sequence
from typing import Any

from leap2gtopt.model import ResultRecord
from leap2gtopt.units import fold

__all__ = ["is_results_sheet", "parse_results_rows"]

logger = logging.getLogger(__name__)

_YEAR_MIN, _YEAR_MAX = 1900, 2200


def as_year(cell: Any) -> int | None:
    """A year header cell (``2017``, ``"2017"``, ``2017.0``) or ``None``."""
    if isinstance(cell, bool) or cell is None:
        return None
    if isinstance(cell, (int, float)):
        if float(cell).is_integer() and _YEAR_MIN <= int(cell) <= _YEAR_MAX:
            return int(cell)
        return None
    text = str(cell).strip()
    if re.fullmatch(r"\d{4}(\.0)?", text):
        year = int(float(text))
        if _YEAR_MIN <= year <= _YEAR_MAX:
            return year
    return None


def as_number(cell: Any) -> float | None:
    """A numeric cell (numbers or numeric strings) or ``None``."""
    if cell is None or isinstance(cell, bool):
        return None
    if isinstance(cell, (int, float)):
        return float(cell)
    text = str(cell).strip().replace(",", "")
    try:
        return float(text)
    except ValueError:
        return None


def _title(rows: Sequence[Sequence[Any]], i: int, prefix: str) -> str | None:
    if i >= len(rows) or not rows[i]:
        return None
    first = rows[i][0]
    if first is None:
        return None
    text = str(first).strip()
    if fold(text).startswith(fold(prefix) + ":"):
        return text.split(":", 1)[1].strip()
    return None


def is_results_sheet(rows: Sequence[Sequence[Any]]) -> bool:
    """True when the sheet starts with a LEAP results-export title block."""
    return any(
        _title(rows, i, "Scenario") is not None for i in range(min(len(rows), 4))
    )


def _split_scenario(text: str) -> tuple[str | None, str]:
    """``"Esc RE, Fuel: Electricidad"`` -> (``"Esc RE"``, filters)."""
    # A LEAP title line, not a CSV record: the scenario is the text before
    # the first comma unless that text is already a "Name: value" filter.
    head, _, rest = text.partition(",")
    if ":" in head:
        return None, text.strip()
    return head.strip(), rest.strip()


def parse_results_rows(
    rows: Sequence[Sequence[Any]], source: str = ""
) -> list[ResultRecord]:
    """Every results table of one sheet (rows as lists of cell values)."""
    out: list[ResultRecord] = []
    i = 0
    while i < len(rows):
        scen_text = _title(rows, i + 1, "Scenario")
        if scen_text is None or not rows[i] or rows[i][0] is None:
            i += 1
            continue
        variable = str(rows[i][0]).strip()
        branch = _title(rows, i + 2, "Branch") or ""
        unit = _title(rows, i + 3, "Units") or ""
        scenario, filters = _split_scenario(scen_text)
        j = i + 4
        while j < len(rows) and not any(as_year(c) for c in rows[j][1:]):
            j += 1
            if j > i + 8:
                break
        if j >= len(rows) or j > i + 8:
            i += 1
            continue
        header = rows[j]
        dimension = str(header[0]).strip() if header[0] is not None else ""
        years = {k: as_year(c) for k, c in enumerate(header) if k > 0}
        k = j + 1
        while k < len(rows) and rows[k] and rows[k][0] is not None:
            item = str(rows[k][0]).strip()
            if fold(item) != "total":
                for col, year in years.items():
                    if year is None or col >= len(rows[k]):
                        continue
                    value = as_number(rows[k][col])
                    if value is not None:
                        out.append(
                            ResultRecord(
                                variable=variable,
                                scenario=scenario,
                                branch=branch,
                                unit=unit,
                                dimension=dimension,
                                item=item,
                                year=year,
                                value=value,
                                filters=filters,
                                source=source,
                            )
                        )
            k += 1
        logger.debug("results table %r in %s: %d rows", variable, source, k - j - 1)
        i = k
    return out
