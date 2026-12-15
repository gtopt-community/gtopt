# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Regulated node-price formulas on an expected nodal marginal cost table.

Deterministic formulas of a PNCP-type node price (Chile: LGSE arts. 162,
165, 167, 168; DS 62 art. 63; DS 88 for prices per intra-day interval),
written without any country-specific data so that any gtopt run can
produce them:

* :func:`basic_energy_price` --
  ``PBE = Σ_i Σ_b CMg·E·(1+r)^-(i-1) / Σ_i Σ_b E·(1+r)^-(i-1)`` over
  ``months`` months from a start month, ``r`` the monthly equivalent of an
  annual rate, per price bus with its own marginal-cost bus and demand
  (energy) bus; optionally per group (e.g. an intra-day interval column);
* :func:`crf_monthly` -- monthly capital recovery factor;
* :func:`peak_power_price` --
  ``[(CTG·FRC_TG + CSE·FRC_SE + CLT·FRC_LT)·CF + Cfijo]·(1+MRT)·(1+FP)``;
* :func:`mean_basic_price` -- ``PBE + Pbpot / (h·load factor)``;
* :func:`market_band` -- the band as a function of ``|PMB/PMM - 1|``;
* :func:`band_coefficient` -- the single factor on the energy part of the
  theoretical average price that brings it to the band limit.

Units are the caller's: the energy price comes out in the unit of the
marginal costs (USD/MWh from ``gtopt_node_price cmg``).
"""

from __future__ import annotations

from collections import defaultdict
from collections.abc import Iterable, Mapping
from dataclasses import dataclass

import pyarrow as pa

__all__ = [
    "BandRule",
    "PriceBus",
    "band_coefficient",
    "basic_energy_price",
    "crf_monthly",
    "market_band",
    "mean_basic_price",
    "monthly_rate",
    "peak_power_price",
]


def monthly_rate(annual_rate: float) -> float:
    """Monthly rate equivalent to ``annual_rate``: ``(1+a)^(1/12) - 1``."""
    return float((1.0 + annual_rate) ** (1.0 / 12.0) - 1.0)


def crf_monthly(annual_rate: float, years: float) -> float:
    """Monthly capital recovery factor over ``years`` at ``annual_rate``."""
    r = monthly_rate(annual_rate)
    n = 12.0 * years
    if r == 0.0:
        return 1.0 / n
    return float(r / (1.0 - (1.0 + r) ** -n))


def peak_power_price(
    *,
    ctg: float,
    frc_tg: float,
    cf: float,
    cfijo: float,
    mrt: float,
    fp: float,
    cse: float = 0.0,
    frc_se: float = 0.0,
    clt: float = 0.0,
    frc_lt: float = 0.0,
) -> float:
    """``[(CTG·FRC_TG + CSE·FRC_SE + CLT·FRC_LT)·CF + Cfijo]·(1+MRT)·(1+FP)``.

    ``CTG``, ``CSE``, ``CLT``: investment of the peak unit, its substation
    and its connection line [currency/kW]; ``FRC_*`` their monthly
    recovery factors; ``CF`` a cost factor; ``Cfijo`` the monthly fixed
    cost [currency/kW/month]; ``MRT`` the theoretical reserve margin and
    ``FP`` the losses factor (fractions).  Result in currency/kW/month.
    """
    capital = ctg * frc_tg + cse * frc_se + clt * frc_lt
    return (capital * cf + cfijo) * (1.0 + mrt) * (1.0 + fp)


def mean_basic_price(
    energy_price: float, power_price: float, load_factor: float, hours: float = 730.0
) -> float:
    """``energy_price + power_price / (hours · load_factor)``.

    With the energy price in currency/kWh and the power price in
    currency/kW/month, ``hours`` is the hours of a month (730).
    """
    if load_factor <= 0:
        raise ValueError("load factor must be positive")
    return energy_price + power_price / (hours * load_factor)


@dataclass(frozen=True)
class BandRule:
    """Market band as a function of ``d = |PMB/PMM - 1|``.

    ``band = low`` for ``d < d_low``; ``slope·d + offset`` for
    ``d_low <= d < d_high``; ``high`` above.  The default is LGSE art. 168
    (5 %; 2/5·d - 2 %; 30 %).
    """

    low: float = 0.05
    d_low: float = 0.30
    slope: float = 0.4
    offset: float = -0.02
    d_high: float = 0.80
    high: float = 0.30


def market_band(delta: float, rule: BandRule | None = None) -> float:
    """Band (fraction) for ``delta = PMB/PMM - 1``."""
    rule = rule or BandRule()
    d = abs(delta)
    if d < rule.d_low:
        return rule.low
    if d < rule.d_high:
        return rule.slope * d + rule.offset
    return rule.high


def band_coefficient(
    theoretical: float, market: float, band: float, energy_part: float
) -> float:
    """Factor ``k`` on the energy part that brings the price to the band.

    ``theoretical`` (PMT) = ``energy_part`` + rest; the target is
    ``market·(1 - band)`` when PMT is below the band and
    ``market·(1 + band)`` when above; ``k = 1`` inside the band.
    """
    if energy_part <= 0:
        raise ValueError("the energy part of the theoretical price must be positive")
    lower, upper = market * (1.0 - band), market * (1.0 + band)
    if lower <= theoretical <= upper:
        return 1.0
    target = lower if theoretical < lower else upper
    return (target - (theoretical - energy_part)) / energy_part


@dataclass(frozen=True)
class PriceBus:
    """A price bus with the buses its marginal cost and energy come from."""

    name: str
    cmg_bus: str
    energy_bus: str

    @classmethod
    def same(cls, name: str) -> PriceBus:
        """Marginal cost and energy of the bus itself."""
        return cls(name, name, name)


def basic_energy_price(
    table: pa.Table,
    buses: Iterable[PriceBus],
    *,
    start: tuple[int, int],
    months: int = 48,
    annual_rate: float = 0.10,
    factor: float = 1.0,
    group: str | None = None,
) -> pa.Table:
    """PBE per price bus (and per ``group`` value when given).

    ``table`` is an expected marginal cost table (``gtopt_node_price
    cmg`` with ``--first-month``): columns ``bus, year, month, cmg_mean,
    energy_mwh`` (block or stage level; every row is one term of the
    sums).  Month ``i = 1`` is ``start``; rows outside ``[start, start +
    months)`` are ignored.  ``factor`` multiplies the result (uniform
    regulatory factors).  Output: ``bus, [group,] pbe, valued_energy,
    energy, months_used``; the last three are discounted sums.
    """
    rate = monthly_rate(annual_rate)
    cols = table.to_pydict()
    if any(y is None for y in cols.get("year", [None])):
        raise ValueError("the table has no year labels: pass --first-month to `cmg`")
    y0, m0 = start
    cmg: dict[tuple[str, int, int, object], float] = {}
    energy: dict[tuple[str, int, int, object], float] = {}
    for idx, bus in enumerate(cols["bus"]):
        i = (cols["year"][idx] - y0) * 12 + (cols["month"][idx] - m0)
        if not 0 <= i < months:
            continue
        g = cols[group][idx] if group else None
        key = (bus, i, cols["block"][idx] if "block" in cols else 0, g)
        cmg[key] = cols["cmg_mean"][idx]
        energy[key] = cols["energy_mwh"][idx]
    by_bus: dict[str, list[tuple[int, int, object]]] = defaultdict(list)
    for bus, i, blk, g in energy:
        by_bus[bus].append((i, blk, g))
    out: dict[str, list[object]] = defaultdict(list)
    for pbus in buses:
        sums: dict[object, list[float]] = defaultdict(lambda: [0.0, 0.0])
        seen: dict[object, set[int]] = defaultdict(set)
        for i, blk, g in by_bus.get(pbus.energy_bus, []):
            price = cmg.get((pbus.cmg_bus, i, blk, g))
            if price is None:
                continue
            e = energy[(pbus.energy_bus, i, blk, g)]
            disc = (1.0 + rate) ** -i
            sums[g][0] += price * e * disc
            sums[g][1] += e * disc
            seen[g].add(i)
        for g in sorted(sums, key=str) or [None]:
            num, den = sums[g] if g in sums else (0.0, 0.0)
            out["bus"].append(pbus.name)
            if group:
                out[group].append(g)
            out["pbe"].append(factor * num / den if den > 0 else None)
            out["valued_energy"].append(num)
            out["energy"].append(den)
            out["months_used"].append(len(seen[g]))
    return pa.table(dict(out))


def price_buses(
    mapping: Mapping[str, tuple[str, str]] | None, names: Iterable[str]
) -> list[PriceBus]:
    """Price buses from ``name -> (cmg_bus, energy_bus)``, else each bus itself."""
    if mapping:
        return [PriceBus(n, c, e) for n, (c, e) in mapping.items()]
    return [PriceBus.same(n) for n in sorted(set(names))]
