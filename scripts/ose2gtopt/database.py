# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The time frame and the stochastic inputs of an OSE2000 case.

* **parameters** (``CalParDat`` / ``CalDatParBlo``): horizon, filler
  years, number of simulations and hydrologies, discount rate, network
  flags;
* **stages** and **blocks** (``EtaBloDatMen``: share of the month hours
  per block, by month and year range);
* **hydrology sequences** (``SecSimHidMen``): the hydrology each
  simulation uses in each month of each year (simulation ``s`` takes
  hydrology ``s`` in the first year, ``s + 1`` in the second, ... in the
  published bases);
* **inflow series** (``Afl*`` tables): weekly or monthly values per named
  element and hydrology record -- flows [m³/s], capacity factors (when
  multiplied by the unit's ``TurRen``), or monthly energy [GWh]
  (``DatEne``).  ``Ind*`` tables (``DatInd``) remap, per element, year,
  hydrology and week, the record that is read (the conditioned first
  year of the study).  The inflow of a stage is the mean of its four
  weeks.
"""

from __future__ import annotations

import logging
from collections import defaultdict
from dataclasses import dataclass, field

from ose2gtopt.calendar import (
    DateSpec,
    Stage,
    build_stages,
    calendar_month,
    in_year_range,
    parse_date,
)
from ose2gtopt.catalog import Catalog
from ose2gtopt.reader import OseTable, fold, get, num

__all__ = ["Inflows", "OseDatabase", "Params"]

logger = logging.getLogger(__name__)


@dataclass
class Params:
    """Calculation parameters (``ParNom`` -> ``ParCam01..``)."""

    values: dict[str, list[str]] = field(default_factory=dict)

    @classmethod
    def from_catalog(cls, cat: Catalog) -> Params:
        """Read every ``params`` table (last value wins)."""
        out: dict[str, list[str]] = {}
        for table in cat.tables("params"):
            cam = [c for c in table.columns if c.startswith("parcam")]
            for row in table.rows:
                name = fold(row.get("parnom", ""))
                if not name or name.startswith("#"):
                    continue
                out[name] = [row.get(c, "").strip() for c in cam]
        return cls(out)

    def text(self, name: str, pos: int = 0, default: str = "") -> str:
        """Field ``pos`` of parameter ``name``."""
        vals = self.values.get(fold(name), [])
        return vals[pos] if pos < len(vals) and vals[pos] else default

    def number(self, name: str, pos: int = 0, default: float = 0.0) -> float:
        """Numeric field ``pos`` of parameter ``name``."""
        value = num(self.text(name, pos))
        return default if value is None else value

    def flag(self, name: str, pos: int = 0, default: bool = False) -> bool:
        """Boolean field ``pos`` of parameter ``name``."""
        text = self.text(name, pos).upper()
        if text in ("T", "F"):
            return text == "T"
        return default


def horizon(params: Params) -> tuple[tuple[int, int], tuple[int, int]]:
    """First and last calendar (year, month) of the study, filler years included."""
    if fold("FecDatOpe") in params.values:
        ini = parse_date(params.text("FecDatOpe", 1))
        fin = parse_date(params.text("FecDatOpe", 2))
        if ini is None or fin is None or ini.year is None or fin.year is None:
            raise ValueError("FecDatOpe needs a dated start and end")
        extra = int(params.number("FecDatOpe", 3))
        return _ym(ini), (_ym(fin)[0] + extra, _ym(fin)[1])
    if fold("EtaIni") in params.values:
        start = parse_date(f"{params.text('EtaIni', 0)}-{params.text('EtaIni', 1)}")
        if start is None or start.year is None:
            raise ValueError("EtaIni needs a month and a year")
        years = int(params.number("CalNOpt") + params.number("CalNRel"))
        first = _ym(start)
        label = first[0] if first[1] >= 4 else first[0] - 1
        return first, (label + max(years, 1), 3)
    raise ValueError("no FecDatOpe / EtaIni parameter: horizon unknown")


def _ym(spec: DateSpec) -> tuple[int, int]:
    return spec.year or 0, calendar_month(spec.hm)


@dataclass
class Inflows:
    """Named inflow series with their hydrology-record remapping."""

    data: dict[str, list[tuple[OseTable, dict[str, str]]]]
    index: dict[str, list[tuple[OseTable, dict[str, str]]]]
    display: dict[str, str] = field(default_factory=dict)
    _cache: dict[tuple[str, int, int, int | None], float | None] = field(
        default_factory=dict, repr=False
    )
    _matches: dict[
        tuple[str, int, int | None, int], tuple[OseTable, dict[str, str]] | None
    ] = field(default_factory=dict, repr=False)
    #: Per series: hydrology (``None`` = any) -> (position, table, row).
    _by_hid: dict[str, dict[int | None, list[tuple[int, OseTable, dict[str, str]]]]] = (
        field(default_factory=dict, repr=False)
    )

    @classmethod
    def from_catalog(cls, cat: Catalog) -> Inflows:
        """Split the ``inflows`` tables into series and index (``DatInd``) rows."""
        data: dict[str, list[tuple[OseTable, dict[str, str]]]] = defaultdict(list)
        index: dict[str, list[tuple[OseTable, dict[str, str]]]] = defaultdict(list)
        display: dict[str, str] = {}
        for table in cat.tables("inflows"):
            if table.month_columns() is None and table.week_columns() is None:
                logger.warning("%s: no month or week columns, skipped", table.path)
                continue
            for row in table.rows:
                name = fold(get(row, "AflNom"))
                display.setdefault(name, get(row, "AflNom"))
                kind = fold(get(row, "AflDatTip"))
                (index if kind == "datind" else data)[name].append((table, row))
        return cls(dict(data), dict(index), display)

    def names(self) -> list[str]:
        """Folded names that have a series."""
        return sorted(self.data)

    def kind(self, name: str) -> str:
        """``datcau`` / ``datene`` of a series (first row)."""
        rows = self.data.get(fold(name), [])
        return fold(get(rows[0][1], "AflDatTip")) if rows else ""

    def has_blocks(self, name: str) -> bool:
        """Whether the series is given per block (``AflIBlo``)."""
        return any(
            num(row.get("afliblo")) is not None
            for _, row in self.data.get(fold(name), [])
        )

    def _records(self, name: str, stage: Stage, hydrology: int) -> list[int]:
        """Record per week (4) for ``hydrology`` in ``stage``."""
        for table, row in self.index.get(name, []):
            if num(row.get("aflhid")) != hydrology:
                continue
            if not in_year_range(row, ("Afl",), stage):
                continue
            weeks = table.week_columns()
            if weeks is not None:
                cols = weeks[4 * stage.hm : 4 * stage.hm + 4]
            else:
                cols = [table.month_columns()[stage.hm]] * 4  # type: ignore[index]
            recs = [num(row.get(c)) for c in cols]
            return [int(r) if r is not None else hydrology for r in recs]
        return [hydrology] * 4

    def value(
        self, name: str, stage: Stage, hydrology: int, block: int | None = None
    ) -> float | None:
        """Mean value of the stage (``None`` when the series has no data)."""
        ckey = (fold(name), stage.index, hydrology, block)
        if ckey not in self._cache:
            self._cache[ckey] = self._value(ckey[0], stage, hydrology, block)
        return self._cache[ckey]

    def _value(
        self, key: str, stage: Stage, hydrology: int, block: int | None
    ) -> float | None:
        rows = self.data.get(key)
        if not rows:
            return None
        by_hid = self._by_hid.get(key)
        if by_hid is None:
            by_hid = defaultdict(list)
            for pos, (table, row) in enumerate(rows):
                hid = num(row.get("aflhid"))
                by_hid[int(hid) if hid is not None else None].append((pos, table, row))
            self._by_hid[key] = by_hid
        records = self._records(key, stage, hydrology)
        total = 0.0
        found = 0
        for week, rec in enumerate(records):
            match = self._match(key, by_hid, stage, rec, block)
            if match is None:
                continue
            table, row = match
            weeks = table.week_columns()
            if weeks is not None:
                val = num(row.get(weeks[4 * stage.hm + week]))
            else:
                months = table.month_columns() or []
                val = num(row.get(months[stage.hm])) if months else None
            if val is not None:
                total += val
                found += 1
        return total / found if found else None

    def _match(
        self,
        key: str,
        by_hid: dict[int | None, list[tuple[int, OseTable, dict[str, str]]]],
        stage: Stage,
        record: int,
        block: int | None,
    ) -> tuple[OseTable, dict[str, str]] | None:
        """First row of ``key`` for the record, block and stage year."""
        mkey = (key, record, block, stage.index)
        if mkey not in self._matches:
            cands = sorted(
                by_hid.get(record, []) + by_hid.get(None, []), key=lambda c: c[0]
            )
            self._matches[mkey] = self._first(
                [(t, r) for _, t, r in cands], stage, record, block
            )
        return self._matches[mkey]

    @staticmethod
    def _first(
        rows: list[tuple[OseTable, dict[str, str]]],
        stage: Stage,
        record: int,
        block: int | None,
    ) -> tuple[OseTable, dict[str, str]] | None:
        for table, row in rows:
            hid = num(row.get("aflhid"))
            if hid is not None and int(hid) != record:
                continue
            blo = num(row.get("afliblo"))
            if blo is not None and block is not None and int(blo) != block:
                continue
            if not in_year_range(row, ("Afl",), stage):
                continue
            return table, row
        return None


@dataclass
class OseDatabase:
    """Stages, blocks, simulations and inflows of one case."""

    catalog: Catalog
    params: Params
    stages: list[Stage]
    block_shares: list[list[float]]
    n_sim: int
    inflows: Inflows
    _sequences: list[tuple[dict[str, str], list[str]]] = field(repr=False)
    _hyd_cache: dict[tuple[int, int], int] = field(default_factory=dict, repr=False)

    @classmethod
    def load(
        cls,
        catalog: Catalog,
        *,
        last: tuple[int, int] | None = None,
        n_sim: int | None = None,
    ) -> OseDatabase:
        """Read the time frame (optionally cut at ``last`` (year, month))."""
        params = Params.from_catalog(catalog)
        first, end = horizon(params)
        if last is not None:
            end = min(end, last)
        stages = build_stages(first, end)
        if not stages:
            raise ValueError("empty horizon")
        shares = [_block_shares(catalog, st) for st in stages]
        sims = n_sim or int(params.number("CalNSim") or params.number("CalNHid") or 1)
        sequences: list[tuple[dict[str, str], list[str]]] = []
        for table in catalog.tables("hydro_sequences"):
            months = table.month_columns()
            if months is None:
                continue
            for row in table.rows:
                if fold(get(row, "SecTip")) == "simsec":
                    sequences.append((row, months))
        return cls(
            catalog=catalog,
            params=params,
            stages=stages,
            block_shares=shares,
            n_sim=sims,
            inflows=Inflows.from_catalog(catalog),
            _sequences=sequences,
        )

    def hydrology(self, stage: Stage, sim: int) -> int:
        """Hydrology record of simulation ``sim`` (1-based) in ``stage``."""
        key = (stage.index, sim)
        if key not in self._hyd_cache:
            self._hyd_cache[key] = self._hydrology(stage, sim)
        return self._hyd_cache[key]

    def _hydrology(self, stage: Stage, sim: int) -> int:
        for row, months in self._sequences:
            if num(row.get("secisim")) != sim:
                continue
            if not in_year_range(row, ("Sec",), stage):
                continue
            value = num(row.get(months[stage.hm]))
            if value is not None:
                return int(value)
        return sim

    def discount_factor(self, stage: Stage) -> float:
        """``(1 + r)^(-h/8760)`` with ``h`` the hours before the stage."""
        rate = self.params.number("TasDesOpt", default=0.0)
        hours = sum(s.hours for s in self.stages[: stage.index])
        return float((1.0 + rate) ** (-hours / 8760.0))


def _block_shares(catalog: Catalog, stage: Stage) -> list[float]:
    """Block shares of the stage's month (``[1.0]`` when not given)."""
    month_name = f"mes{stage.month_name}"
    for table in catalog.tables("blocks"):
        for row in table.rows:
            if fold(get(row, "EtaNom")) != month_name:
                continue
            if not in_year_range(row, ("", "Eta"), stage):
                continue
            count = int(num(get(row, "NBlo", "EtaNBlo")) or 0)
            shares = [num(row.get(f"blo{i:02d}")) for i in range(1, count + 1)]
            if count and all(s is not None for s in shares):
                vals = [float(s) for s in shares if s is not None]
                bad = [s for s in vals if s <= 0.0]
                if bad:
                    raise ValueError(
                        f"{table.path.name}: {month_name} {stage.year} has "
                        f"non-positive block share(s) {bad}; a block cannot "
                        "have a zero or negative duration"
                    )
                if any(s > 1.0 for s in vals):
                    logger.warning(
                        "%s: %s %d block shares %s are not fractions "
                        "(> 1); they are normalised by their sum",
                        table.path.name,
                        month_name,
                        stage.year,
                        vals,
                    )
                total = sum(vals)
                return [s / total for s in vals]
    logger.warning("no block shares for %s %d: one block", month_name, stage.year)
    return [1.0]
