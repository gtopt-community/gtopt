# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Published OSE2000 marginal costs as a long table.

OSE2000 writes the expected marginal cost per bar in ``BarSisCMgEta*.csv``
(``BarCMgMed`` mean and ``BarCMgSig`` standard deviation over the
simulations, in US$/MWh, with the bar energy ``BarDemEne`` in GWh), per
stage (``...Eta.csv``) or per stage and block (``...EtaBlo*.csv``, one file
per block in older bases).  :func:`read_reference` returns one row per
(year, month, block, bar), the layout the gtopt-side tables use, so the
two can be joined on (year, month, block, bar).
"""

from __future__ import annotations

from collections.abc import Iterable
from pathlib import Path

import pyarrow as pa

from ose2gtopt.calendar import calendar_month, hydro_month
from ose2gtopt.reader import MONTHS, fold, get, num, read_table

__all__ = ["read_reference"]

_FIELDS = (
    ("cmg_mean", ("BarCMgMed [US$/MWh]", "BarCMgMed")),
    ("cmg_std", ("BarCMgSig [US$/MWh]", "BarCMgSig")),
    ("energy_gwh", ("BarDemEne [GWh]", "BarDemEne")),
)


def _month(name: str) -> int:
    key = fold(name).removeprefix("mes")[:3]
    return calendar_month(MONTHS.index(key))


def read_reference(paths: Iterable[str | Path]) -> pa.Table:
    """Rows ``year, month, block, bar, cmg_mean, cmg_std, energy_gwh``.

    ``year`` is the calendar year of the month (OSE2000 labels rows with
    the hydrological year); ``block`` is 0 for stage-level files.
    """
    cols: dict[str, list] = {
        k: []
        for k in ("year", "month", "block", "bar", "cmg_mean", "cmg_std", "energy_gwh")
    }
    for path in paths:
        table = read_table(path)
        stem = fold(Path(path).stem)
        file_block = 0
        if "-blo" in stem:
            file_block = int(stem.rsplit("-blo", 1)[1] or 0)
        for row in table.rows:
            month = _month(get(row, "EtaNom"))
            label = int(num(get(row, "Año", "Ano")) or 0)
            year = label if hydro_month(month) <= 8 else label + 1
            block = int(num(get(row, "IBlo")) or file_block)
            cols["year"].append(year)
            cols["month"].append(month)
            cols["block"].append(block)
            cols["bar"].append(get(row, "BarNom"))
            for key, names in _FIELDS:
                cols[key].append(num(get(row, *names)))
    return pa.table(
        {
            "year": pa.array(cols["year"], pa.int32()),
            "month": pa.array(cols["month"], pa.int32()),
            "block": pa.array(cols["block"], pa.int32()),
            "bar": pa.array(cols["bar"], pa.string()),
            "cmg_mean": pa.array(cols["cmg_mean"], pa.float64()),
            "cmg_std": pa.array(cols["cmg_std"], pa.float64()),
            "energy_gwh": pa.array(cols["energy_gwh"], pa.float64()),
        }
    )
