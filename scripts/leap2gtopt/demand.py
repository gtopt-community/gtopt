# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LEAP demand tree walk: final energy by branch x fuel x region x year.

This reproduces LEAP's demand accounting (the D0 of the gtopt case is
projected here, outside the LP).  Along a branch path::

    activity  = product of the Activity Levels (first absolute level,
                then shares in %; a missing absolute level is taken from
                the linked Key Assumption)
    final     = activity x Final Energy Intensity          (final method)
    useful    = activity x Useful Energy Intensity          (useful method)
    leaf FE   = final x fuel share                          (final)
              = useful x useful share / efficiency          (useful)
              = Total Energy x shares                       (energy method)

A branch uses the method whose intensity the most specific scenario in
the inheritance chain defines (a scenario's useful intensity overrides a
base-year final intensity); within one method one share variable applies
per level (useful: Activity Level %, else Fuel Share; final: Fuel Share,
else Activity Level %).  Values of a year missing in every record hold
the last earlier value (LEAP keeps the last value of a data series).

Everything that cannot be computed is counted in :class:`DemandIssues`
and listed by the CLI; nothing is dropped silently.
"""

from __future__ import annotations

import logging
from collections import Counter, defaultdict
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field

import numpy as np
import pandas as pd

from leap2gtopt.expressions import (
    Evaluation,
    ExpressionError,
    evaluate,
    is_remainder,
    remainder_total,
)
from leap2gtopt.fuels import FuelCatalog
from leap2gtopt.model import (
    BASE_SCENARIO,
    DataRecord,
    LeapData,
    canonical_root,
    canonical_variable,
)
from leap2gtopt.units import (
    ActivityUnit,
    UnitError,
    activity_ratio,
    energy_factor,
    fold,
    is_share_unit,
    parse_activity_unit,
    physical_factor,
    split_intensity_unit,
)

__all__ = [
    "DEMAND_COLUMNS",
    "DemandIssues",
    "DemandOptions",
    "Series",
    "SeriesResolver",
    "compute_final_energy",
]

logger = logging.getLogger(__name__)

DEMAND_COLUMNS = (
    "scenario",
    "region",
    "year",
    "sector",
    "subsector",
    "branch",
    "fuel",
    "fuel_label",
    "route",
    "value_tj",
)

Path = tuple[str, ...]


def _p(path: Path) -> str:
    """LEAP-style backslash path."""
    return "\\".join(path)


@dataclass
class DemandOptions:
    """Knobs of the tree walk."""

    #: Demand path (backslash string, without root) -> key-assumption path.
    activity_links: Mapping[str, str] = field(default_factory=dict)
    #: Energy unit assumed when an intensity/total has no unit.
    default_energy_unit: str | None = None
    #: Link a demand branch to the key assumption whose name ends with it.
    auto_links: bool = True
    #: LEAP base year (Current Accounts); default: the first year.
    base_year: int | None = None


@dataclass
class DemandIssues:
    """Counts of what the walk could not compute, by kind and item."""

    counts: Counter[tuple[str, str]] = field(default_factory=Counter)

    def add(self, kind: str, item: str, n: int = 1) -> None:
        """Count one issue."""
        self.counts[(kind, item)] += n

    def by_kind(self) -> dict[str, list[tuple[str, int]]]:
        """Issues grouped by kind, most frequent first."""
        out: dict[str, list[tuple[str, int]]] = defaultdict(list)
        for (kind, item), n in self.counts.most_common():
            out[kind].append((item, n))
        return dict(out)


@dataclass
class Series:
    values: np.ndarray
    unit: str | None
    rank: int  # 0 = most specific scenario; larger = more generic
    remainder: float | None = None  # Remainder(x): x minus the siblings


class SeriesResolver:
    """Scenario/region/year resolution of record series (memoised)."""

    # pylint: disable-next=too-many-arguments,too-many-positional-arguments
    def __init__(
        self,
        records: Sequence[DataRecord],
        chain: Sequence[str],
        years: Sequence[int],
        base_year: int,
        issues: DemandIssues,
    ) -> None:
        self.years = list(years)
        self.base_year = base_year
        self.issues = issues
        order = [*chain, None, BASE_SCENARIO]
        self.rank = {name: i for i, name in enumerate(order)}
        self.index: dict[tuple[str, Path, str], list[DataRecord]] = defaultdict(list)
        for rec in records:
            if rec.scenario in self.rank:
                self.index[(rec.root, rec.branch, rec.variable)].append(rec)
        for recs in self.index.values():
            recs.sort(key=lambda r: self.rank[r.scenario])
        self.cache: dict[tuple[str, Path, str, str | None], Series | None] = {}
        self.busy: set[tuple[str, Path, str, str | None]] = set()

    def has(self, root: str, path: Path, variable: str) -> bool:
        """True when any record exists for the branch variable."""
        return (root, path, variable) in self.index

    def series(
        self, root: str, path: Path, variable: str, region: str | None
    ) -> Series | None:
        """The resolved yearly series, or ``None`` without records."""
        key = (root, path, variable, region)
        if key in self.cache:
            return self.cache[key]
        if key in self.busy:
            raise ExpressionError(f"reference cycle at {root}\\{_p(path)}")
        self.busy.add(key)
        try:
            result = self._build(root, path, variable, region)
        finally:
            self.busy.discard(key)
        self.cache[key] = result
        return result

    def _build(
        self, root: str, path: Path, variable: str, region: str | None
    ) -> Series | None:
        recs = [
            r
            for r in self.index.get((root, path, variable), ())
            if r.region is None or r.region == region
        ]
        if not recs:
            return None
        remainder = next(
            (r for r in recs if r.expression and is_remainder(r.expression)), None
        )
        if remainder is not None and remainder is recs[0]:
            total = remainder_total(remainder.expression or "")
            return Series(
                np.full(len(self.years), np.nan),
                remainder.unit,
                self.rank[remainder.scenario],
                remainder=total,
            )
        out = np.full(len(self.years), np.nan)
        used: DataRecord | None = None
        failed: set[int] = set()
        base_i = (
            self.years.index(self.base_year) if self.base_year in self.years else -1
        )
        for i, year in enumerate(self.years):
            base = (
                out[base_i] if 0 <= base_i < i and not np.isnan(out[base_i]) else None
            )
            for j, rec in enumerate(recs):
                if j in failed:
                    continue
                try:
                    value = self._value(
                        rec, year, out[i - 1] if i else np.nan, region, base
                    )
                except ExpressionError as err:
                    self.issues.add("expression", f"{rec.path} [{rec.scenario}]: {err}")
                    failed.add(j)
                    continue
                if value is None:
                    continue
                out[i] = value
                used = used or rec
                break
        if used is None:
            return None
        _ffill(out)
        return Series(out, used.unit, self.rank[used.scenario])

    def _value(
        self,
        rec: DataRecord,
        year: int,
        previous: float,
        region: str | None,
        base: float | None = None,
    ) -> float | None:
        if rec.values:
            if year in rec.values:
                return rec.values[year]
            last = max(rec.values)
            return rec.values[last] if year > last else None
        if not rec.expression or is_remainder(rec.expression):
            return None
        if rec.scenario != BASE_SCENARIO and year <= self.base_year:
            return None

        def ref(path: str, var: str | None, ref_year: int) -> float:
            return self._ref(path, var, ref_year, region)

        ctx = Evaluation(
            year,
            self.base_year,
            None if np.isnan(previous) else float(previous),
            ref,
            None if base is None else float(base),
        )
        return evaluate(rec.expression, ctx)

    def _ref(self, path: str, var: str | None, year: int, region: str | None) -> float:
        parts = [p for p in path.split("\\") if p]
        root = canonical_root(parts[0]) if parts else None
        if root is None:
            raise ExpressionError(f"unknown reference root in {path!r}")
        variable = canonical_variable(var) if var else "activity_level"
        if variable is None:
            raise ExpressionError(f"unknown variable {var!r} in reference {path!r}")
        series = self.series(root, tuple(parts[1:]), variable, region)
        if series is None or year not in self.years:
            raise ExpressionError(f"unresolved reference {path!r} in {year}")
        value = series.values[self.years.index(year)]
        if np.isnan(value):
            raise ExpressionError(f"reference {path!r} has no value in {year}")
        return float(value)


def _ffill(arr: np.ndarray) -> None:
    last = np.nan
    for i, value in enumerate(arr):
        if np.isnan(value):
            arr[i] = last
        else:
            last = value


def _auto_links(
    demand_paths: Sequence[Path], key_paths: Sequence[Path], issues: DemandIssues
) -> dict[Path, Path]:
    """Demand branch -> key assumption named after it.

    ``Industria\\Cemento`` links to ``Producción Cemento`` and
    ``Industry`` to ``Industry Production`` (the demand name as the first or
    last word(s)); ties go to the shortest name and are reported.
    """
    links: dict[Path, Path] = {}

    def norm(text: str) -> str:
        return fold(text).replace("_", " ")

    for dpath in demand_paths:
        name = norm(dpath[-1])
        above_path = [norm(a) for a in dpath[:-1]]
        matches = [
            k
            for k in key_paths
            # the key sits at or above the demand branch's level ...
            if [norm(a) for a in k[:-1]] == above_path[: len(k) - 1]
            # ... and is named after it.
            and (
                norm(k[-1]) == name
                or norm(k[-1]).endswith(" " + name)
                or norm(k[-1]).startswith(name + " ")
            )
        ]
        if len(matches) > 1:
            # Prefer the key named after an ancestor too (CASA_PRE2000 for
            # Residencial\Casa\...\PRE2000), then the same top branch.
            above = [norm(a) for a in dpath[:-1]]
            named = [k for k in matches if any(a in norm(k[-1]) for a in above)]
            matches = named or matches
        if dpath[0] and len(matches) > 1:
            same = [k for k in matches if fold(k[0]) == fold(dpath[0])]
            matches = same or matches
        if not matches:
            continue
        matches.sort(key=lambda k: (len(k[-1]), k))
        if len(matches) > 1:
            issues.add(
                "ambiguous activity link",
                f"{_p(dpath)} -> {_p(matches[0])} "
                f"(of {len(matches)}; use --activity-links)",
            )
        links[dpath] = matches[0]
    return links


class _Walker:
    # pylint: disable=too-many-instance-attributes
    def __init__(
        self,
        data: LeapData,
        catalog: FuelCatalog,
        scenario: str | None,
        years: Sequence[int],
        opts: DemandOptions,
        issues: DemandIssues,
    ) -> None:
        self.catalog = catalog
        self.opts = opts
        self.issues = issues
        self.scenario = scenario or BASE_SCENARIO
        demand = [r for r in data.records if r.root in {"demand", "key"}]
        self.res = SeriesResolver(
            demand, data.chain(scenario), years, opts.base_year or years[0], issues
        )
        self.years = list(years)
        self.children: dict[Path, list[Path]] = defaultdict(list)
        nodes: set[Path] = set()
        for rec in demand:
            if rec.root == "demand":
                for i in range(1, len(rec.branch) + 1):
                    nodes.add(rec.branch[:i])
        for node in sorted(nodes):
            if len(node) > 1:
                self.children[node[:-1]].append(node)
        self.roots = sorted(n for n in nodes if len(n) == 1)
        self.regions: list[str | None] = [
            *sorted({r.region for r in demand if r.region is not None}, key=_region_key)
        ] or [None]
        key_paths = sorted(
            {
                r.branch
                for r in demand
                if r.root == "key" and r.branch and r.variable == "activity_level"
            }
        )
        self.links: dict[Path, Path] = {}
        if opts.auto_links:
            # A branch whose subtree states its own absolute activity is
            # already driven (LEAP multiplies activities down the tree).
            driven = {
                r.branch[:i]
                for r in demand
                if r.root == "demand"
                and r.variable == "activity_level"
                and r.unit is not None
                and not is_share_unit(r.unit)
                for i in range(1, len(r.branch) + 1)
            }
            free = sorted(n for n in nodes if n not in driven)
            self.links.update(_auto_links(free, key_paths, issues))
        for dpath, kpath in opts.activity_links.items():
            self.links[_split(dpath)] = _split(kpath)
        self.rows: list[tuple[object, ...]] = []

    def energy_tj(self, unit: str | None, where: Path) -> float | None:
        unit = unit or self.opts.default_energy_unit
        try:
            return energy_factor(unit) if unit else None
        except UnitError:
            pass
        phys = self.physical_tj(unit, where)
        if phys is not None:
            return phys
        self.issues.add("energy unit", f"{unit!r} at {_p(where)}")
        return None

    def activity_unit(
        self, unit: str | None, above: ActivityUnit | None, where: Path
    ) -> ActivityUnit:
        """Unit of an absolute activity, cancelling ``num/den`` like LEAP.

        ``Million Person`` above ``Passenger-km/Person`` gives activity in
        million passenger-km.  A plain unit below an absolute activity
        (saturations entered as counts) keeps the unit above.
        """
        if unit is None or "/" not in unit:
            return parse_activity_unit(unit) if above is None else above
        num_text, den_text = unit.split("/", 1)
        num = parse_activity_unit(num_text.strip())
        den = parse_activity_unit(den_text.strip())
        if above is None:
            return ActivityUnit(num.scale / den.scale, num.base)
        if above.base and den.base and above.base != den.base:
            self.issues.add(
                "activity/intensity units",
                f"{_p(where)}: activity {unit!r} below {above.base!r}",
            )
        return ActivityUnit(above.scale * num.scale / den.scale, num.base)

    def physical_tj(self, unit: str | None, where: Path) -> float | None:
        """TJ per physical unit (litre, tonne, ...) of the fuel ``where`` names."""
        fuel = self.catalog.resolve(where[-1]) if where else None
        if fuel is None or not fuel.physical:
            return None
        try:
            return physical_factor(unit, fuel.physical)
        except UnitError:
            return None

    def intensity_tj(
        self, unit: str | None, act_unit: ActivityUnit | None, where: Path
    ) -> float | None:
        """TJ per (activity unit) of an intensity unit."""
        if unit is None or "/" not in unit:
            factor = self.energy_tj(unit, where)
            return factor
        try:
            efac, per = split_intensity_unit(unit)
        except UnitError:
            num, den = unit.split("/", 1)
            phys = self.physical_tj(num.strip(), where)
            if phys is None:
                self.issues.add("intensity unit", f"{unit!r} at {_p(where)}")
                return None
            efac, per = phys, parse_activity_unit(den.strip())
        if act_unit is None:
            return efac
        try:
            return efac * activity_ratio(act_unit, per)
        except UnitError as err:
            self.issues.add("activity/intensity units", f"{_p(where)}: {err}")
            return efac * act_unit.scale / per.scale

    def _filled(self, ser: Series, node: Path, variable: str) -> np.ndarray:
        """``ser.values`` with the years LEAP gives no value for as 0.

        Those are the years before a variable's first data year (values
        are only forward-filled).  The zeros are counted as an issue so
        they never pass silently.
        """
        gaps = int(np.isnan(ser.values).sum())
        if gaps:
            self.issues.add(
                "years without data (taken as 0)",
                f"{_p(node)} {variable}: {gaps} year(s)",
            )
        return np.nan_to_num(ser.values)

    def share_pct(
        self, share: Series, node: Path, variable: str, region: str | None
    ) -> np.ndarray:
        """Share values in %, resolving ``Remainder(x)`` against siblings."""
        if share.remainder is None:
            return self._filled(share, node, variable)
        others = np.zeros(len(self.years))
        for sib in self.children.get(node[:-1], []):
            if sib == node:
                continue
            ser = self.res.series("demand", sib, variable, region)
            if ser is not None and ser.remainder is None:
                others += np.nan_to_num(ser.values)
        return share.remainder - others

    def run(self) -> pd.DataFrame:
        for region in self.regions:
            for root in self.roots:
                self.walk(root, region, None, None, None, None)
        frame = pd.DataFrame(self.rows, columns=list(DEMAND_COLUMNS))
        return frame

    # pylint: disable-next=too-many-arguments,too-many-positional-arguments
    def walk(
        self,
        node: Path,
        region: str | None,
        act: np.ndarray | None,
        act_unit: ActivityUnit | None,
        mode: str | None,
        amount: np.ndarray | None,
    ) -> None:
        series = self.res.series
        al = series("demand", node, "activity_level", region)
        if al is None and act is None and node in self.links:
            al = series("key", self.links[node], "activity_level", region)
        fs = series("demand", node, "fuel_share", region)
        te = series("demand", node, "total_energy", region)
        uei = series("demand", node, "useful_intensity", region)
        fei = series("demand", node, "final_intensity", region)

        # 1. Activity level (absolute or share) before any intensity.
        share_used = False
        if al is not None and mode is None:
            if is_share_unit(al.unit) or (al.unit is None and act is not None):
                if act is None:
                    self.issues.add("share without activity", _p(node))
                else:
                    pct = self.share_pct(al, node, "activity_level", region)
                    act = act * pct / 100.0
            else:
                act = (
                    self._filled(al, node, "activity_level")
                    if act is None
                    else act * self._filled(al, node, "activity_level")
                )
                act_unit = self.activity_unit(al.unit, act_unit, node)

        # 2. Intensities / total energy define the method at this level.
        method = _pick_method(te, uei, fei)
        if method == "energy" and te is not None:
            factor = self.energy_tj(te.unit, node)
            if factor is not None:
                amount = self._filled(te, node, "total_energy") * factor
                mode = "energy"
        elif (inten := uei if method == "useful" else fei) is not None and method in {
            "useful",
            "final",
        }:
            if act is None:
                self.issues.add("intensity without activity", _p(node))
            else:
                factor = self.intensity_tj(inten.unit, act_unit, node)
                if factor is not None:
                    inten_v = self._filled(inten, node, f"{method}_intensity")
                    amount, mode = act * inten_v * factor, method
                    share_used = True  # the intensity level has no share
        # 3. One share per level below the intensity level.
        if mode is not None and amount is not None and not share_used:
            first, second = (al, fs) if mode == "useful" else (fs, al)
            share = first if first is not None else second
            if share is not None and (
                share is fs or is_share_unit(share.unit) or share.unit is None
            ):
                var = "fuel_share" if share is fs else "activity_level"
                amount = amount * self.share_pct(share, node, var, region) / 100.0

        kids = self.children.get(node, [])
        if kids:
            for kid in kids:
                self.walk(kid, region, act, act_unit, mode, amount)
            return
        self.leaf(node, region, mode, amount)

    def leaf(
        self,
        node: Path,
        region: str | None,
        mode: str | None,
        amount: np.ndarray | None,
    ) -> None:
        where = _p(node)
        if mode is None or amount is None:
            if self.res.has("demand", node, "activity_level") or len(node) > 1:
                self.issues.add("no intensity", where)
            return
        if mode == "useful":
            eff = self.res.series("demand", node, "efficiency", region)
            if eff is None:
                self.issues.add("no efficiency (100% used)", where)
            else:
                pct = np.nan_to_num(eff.values) / 100.0
                if np.any((pct <= 0) & (amount != 0)):
                    self.issues.add("zero efficiency (leaf dropped)", where)
                amount = np.where(pct > 0, amount / np.where(pct > 0, pct, 1.0), 0.0)
        label = node[-1]
        fuel = self.catalog.resolve(label)
        if fuel is None:
            self.issues.add("unmapped fuel", label)
            key, route = f"unmapped:{label}", "pending"
        else:
            key, route = fuel.key, fuel.route
            if self.catalog.is_technology_alias(label):
                self.issues.add("technology mapped to fuel", f"{label} -> {key}")
        sector = node[0]
        subsector = node[1] if len(node) > 2 else ""
        for year, value in zip(self.years, amount):
            if value and not np.isnan(value):
                self.rows.append(
                    (
                        self.scenario,
                        region,
                        year,
                        sector,
                        subsector,
                        where,
                        key,
                        label,
                        route,
                        float(value),
                    )
                )


def _pick_method(
    te: Series | None, uei: Series | None, fei: Series | None
) -> str | None:
    """Method of the most specific scenario; ties: energy > useful > final."""
    best: tuple[int, int, str] | None = None
    for tie, (name, series) in enumerate(
        (("energy", te), ("useful", uei), ("final", fei))
    ):
        if series is not None:
            cand = (series.rank, tie, name)
            if best is None or cand < best:
                best = cand
    return None if best is None else best[2]


def _split(path: str) -> Path:
    parts = [p for p in path.split("\\") if p]
    if parts and fold(parts[0]) in {
        "demand",
        "demanda",
        "key assumptions",
        "supuestos clave",
    }:
        parts = parts[1:]
    return tuple(parts)


def _region_key(region: str) -> tuple[int, object]:
    return (0, int(region)) if region.isdigit() else (1, region)


def compute_final_energy(
    data: LeapData,
    catalog: FuelCatalog,
    scenario: str | None,
    years: Sequence[int],
    opts: DemandOptions | None = None,
    issues: DemandIssues | None = None,
) -> pd.DataFrame:
    """Final energy [TJ] per scenario/region/year/branch/fuel (long form)."""
    issues = issues if issues is not None else DemandIssues()
    walker = _Walker(data, catalog, scenario, years, opts or DemandOptions(), issues)
    frame = walker.run()
    logger.info(
        "scenario %s: %d final-energy values, %.1f TJ in %s",
        walker.scenario,
        len(frame),
        frame["value_tj"].sum() if len(frame) else 0.0,
        years[0] if years else "-",
    )
    return frame
