# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Check the projected D0 against LEAP's own results exports.

Every "final energy demand" table of a LEAP results export is a sum of
the demand-tree leaves under one branch, optionally restricted to a fuel
or a region; the same sum over the converter's final-energy table gives
the comparison.  The row dimension decides what varies:

* ``Branch`` -> the row is a child branch of the title branch;
* ``Fuel``   -> the row is a fuel (resolved through the fuel catalogue);
* ``Region`` -> the row is a region (``Región 3`` matches region ``3``).
"""

from __future__ import annotations

import re
from collections.abc import Sequence

import pandas as pd

from leap2gtopt.fuels import FuelCatalog
from leap2gtopt.model import ResultRecord, canonical_root
from leap2gtopt.units import UnitError, energy_factor, fold

__all__ = ["CHECK_COLUMNS", "check_against_results"]

CHECK_COLUMNS = ["table", "year", "item", "leap_tj", "gtopt_tj", "rel_diff"]


def _is_final_demand(variable: str) -> bool:
    key = fold(variable)
    return "demand" in key and ("final" in key or "energy" in key)


def _region(label: str) -> str:
    match = re.search(r"(\d+)\s*$", label)
    return match.group(1) if match else label


def _fuel_filter(filters: str, catalog: FuelCatalog) -> str | None:
    match = re.search(r"fuel\s*:\s*([^,]+)", filters, re.IGNORECASE)
    if not match:
        return None
    fuel = catalog.resolve(match.group(1).strip())
    return fuel.key if fuel else f"unmapped:{match.group(1).strip()}"


def check_against_results(
    final: pd.DataFrame, results: Sequence[ResultRecord], catalog: FuelCatalog
) -> pd.DataFrame:
    """One row per (results table, year, row item): LEAP vs converter TJ."""
    rows: list[tuple[object, ...]] = []
    if final.empty:
        return pd.DataFrame(rows, columns=CHECK_COLUMNS)
    branch_parts = final["branch"].str.split("\\", regex=False)
    for rec in results:
        if not _is_final_demand(rec.variable):
            continue
        try:
            factor = energy_factor(rec.unit)
        except UnitError:
            continue
        title = [p for p in rec.branch.split("\\") if p]
        if title and canonical_root(title[0]) == "demand":
            title = title[1:]
        mask = final["year"] == rec.year
        mask &= branch_parts.map(lambda parts, t=title: parts[: len(t)] == t)
        dim = fold(rec.dimension)
        if dim == "branch":
            depth, item_key = len(title), fold(rec.item)
            mask &= branch_parts.map(
                lambda parts, d=depth, item=item_key: (
                    len(parts) > d and fold(parts[d]) == item
                )
            )
        elif dim in {"fuel", "combustible"}:
            fuel = catalog.resolve(rec.item)
            mask &= final["fuel"] == (fuel.key if fuel else f"unmapped:{rec.item}")
        elif dim in {"region", "región"}:
            mask &= final["region"].astype(str) == _region(rec.item)
        else:
            continue
        only_fuel = _fuel_filter(rec.filters, catalog)
        if only_fuel is not None:
            mask &= final["fuel"] == only_fuel
        ours = float(final.loc[mask, "value_tj"].sum())
        leap = rec.value * factor
        rel = (
            (ours - leap) / abs(leap) if leap else (0.0 if ours == 0 else float("inf"))
        )
        table = f"{rec.source}: {rec.variable} | {rec.branch} | {rec.filters}"
        rows.append((table, rec.year, rec.item, leap, ours, rel))
    return pd.DataFrame(rows, columns=CHECK_COLUMNS)
