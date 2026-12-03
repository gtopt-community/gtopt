# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Customer-side DER schedules (behind-the-meter battery / genset rules).

A customer's battery or backup genset is operated by the CUSTOMER, against
its own bill, not by the DSO.  gtopt's LP only knows system costs, so
encoding a customer rule as LP bounds would either be wrong (a greedy rule
is not an optimum) or non-convex.  Instead the rule is simulated here, per
customer, on its own hourly profiles, and the resulting injections are
passed to gtopt as FIXED schedules (a forced charge ``Demand`` and a
discharge ``Generator`` with ``pmin = pmax``; see
:func:`opendss2gtopt.prosumer.fixed_schedule_elements`).

Modes
-----
* :func:`self_consumption` — charge the PV surplus, discharge to cover the
  net load (residential net billing: BT1 pays a flat energy price and
  credits injections, so there is no operating signal beyond this; a
  DSO-optimal residential battery is a policy / VPP scenario, modelled in
  gtopt as a native ``Battery``).
* :func:`time_of_use` — charge in the cheapest hours, discharge in the
  dearest (energy-price arbitrage of the customer).
* :func:`export_limited` — store only the PV above an export limit.
* :func:`peak_shave` — keep the net demand billed by a :class:`BillingPeak`
  below the lowest reachable threshold (battery, genset or both; the
  genset covers what the battery cannot).
* :func:`optimal_under_tariff` — a small per-customer LP / MILP (scipy
  HiGHS) minimising the customer's bill: energy, the billing-peak charges
  and the genset fuel.  This is CUSTOMER-optimal, not system-optimal.

Billing peaks are generic (:class:`BillingPeak`): a window (months, hours
of the day), a metric (``max`` over the window, ``mean_top_n`` of the N
highest window hours, ``coincident`` = mean demand at given system-peak
hours) and a price per kW-month.  Presets: :func:`at43` (regulated C&I,
Chilean AT4.3 / BT4.3: punta + demanda máxima leída) and
:func:`cliente_libre` (unregulated customer: demand in the system
peak-control hours, which drives its potencia de suficiencia allocation,
plus an optional distribution toll per kW of peak).

All powers are in kW and energies in kWh per hourly step (``dt = 1 h``).
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass, field
from typing import Any

import numpy as np
import numpy.typing as npt
from scipy import optimize, sparse

#: a numeric series: a list, tuple or 1-D numpy array
Series = Sequence[float] | npt.NDArray[np.floating[Any]]

FloatArray = npt.NDArray[np.float64]

METRICS = ("max", "mean_top_n", "top_n_mean", "coincident")
WINTER = frozenset(range(4, 10))  # April–September
ALL_MONTHS = frozenset(range(1, 13))
ALL_HOURS = frozenset(range(24))


@dataclass(frozen=True)
class Calendar:
    """Month (1–12), hour of day (0–23) and working-day flag (``False``
    on weekends and holidays; default all working) of every hour."""

    months: tuple[int, ...]
    hours: tuple[int, ...]
    working: tuple[bool, ...] = ()

    def __post_init__(self) -> None:
        if len(self.months) != len(self.hours):
            raise ValueError("months and hours differ in length")
        if self.working and len(self.working) != len(self.hours):
            raise ValueError("working flags and hours differ in length")

    def is_working(self, t: int) -> bool:
        """Working day (not weekend / holiday) at hour index ``t``."""
        return self.working[t] if self.working else True

    def __len__(self) -> int:
        return len(self.hours)

    @classmethod
    def days(cls, month: int, ndays: int = 1) -> Calendar:
        """``ndays`` consecutive days of ``month``."""
        return cls(months=(month,) * (24 * ndays), hours=tuple(range(24)) * ndays)


@dataclass(frozen=True)
class BillingPeak:
    """A demand charge on the customer's grid import.

    ``metric``: ``max`` (peak of the window), ``mean_top_n`` (mean of the
    ``n`` highest window hours) or ``coincident`` (mean import at the
    ``coincident_hours`` indices of the horizon, e.g. the system's
    peak-control hours).  The charge is ``price × metric`` per billing
    month; the simulated horizon is taken as one month.
    """

    name: str
    price: float  # $/kW-month
    months: frozenset[int] = ALL_MONTHS
    hours: frozenset[int] = ALL_HOURS
    metric: str = "max"
    n: int = 1
    coincident_hours: tuple[int, ...] = ()
    working_days_only: bool = False

    def __post_init__(self) -> None:
        if self.metric not in METRICS:
            raise ValueError(f"unknown billing metric '{self.metric}'")
        if self.metric == "top_n_mean":  # alias
            object.__setattr__(self, "metric", "mean_top_n")
        if self.metric == "mean_top_n" and self.n < 1:
            raise ValueError("mean_top_n needs n >= 1")

    def window(self, cal: Calendar) -> list[int]:
        """Indices of the horizon hours this charge looks at."""
        if self.metric == "coincident":
            return [t for t in self.coincident_hours if 0 <= t < len(cal)]
        return [
            t
            for t in range(len(cal))
            if cal.months[t] in self.months
            and cal.hours[t] in self.hours
            and (cal.is_working(t) or not self.working_days_only)
        ]

    def value(self, grid: Series, cal: Calendar) -> float:
        """Billed demand [kW] of an import profile (exports count as 0)."""
        w = self.window(cal)
        if not w:
            return 0.0
        x = np.maximum(np.asarray(grid, dtype=float)[w], 0.0)
        if self.metric == "max":
            return float(x.max())
        if self.metric == "mean_top_n":
            k = min(self.n, len(x))
            return float(np.sort(x)[-k:].mean())
        return float(x.mean())


def at43(
    punta_price: float = 9.0,
    leida_price: float = 1.5,
    *,
    months: frozenset[int] = WINTER,
    hours: frozenset[int] = frozenset(range(18, 22)),
) -> list[BillingPeak]:
    """Regulated C&I AT4.3 / BT4.3: punta (max demand in the punta window,
    Apr–Sep 18:00–22:00 by default) + demanda máxima leída (all hours).
    Prices in $/kW-month are placeholders: pass the distributor's tariff.
    """
    return [
        BillingPeak("punta", punta_price, months=months, hours=hours),
        BillingPeak("leida", leida_price),
    ]


def cliente_libre(  # pylint: disable=too-many-arguments
    capacity_price: float = 8.0,
    *,
    months: frozenset[int] = WINTER,
    hours: frozenset[int] = frozenset(range(18, 22)),
    n: int = 52,
    control_hours: Sequence[int] = (),
    dx_max_price: float = 0.0,
    dx_punta_price: float = 0.0,
) -> list[BillingPeak]:
    """Unregulated customer (cliente libre).

    Potencia de suficiencia: the mean of the customer's ``n`` = 52
    highest hourly demands in the peak-control period (18:00–22:00 of
    working days, excluding holidays — mark them in the
    :class:`Calendar`; April–September by default, ``months`` is
    configurable: e.g. 2026 April–August).  With ``control_hours``
    (horizon indices of the system's 52 peak hours) the ``coincident``
    variant is billed instead.  A distribution-connected cliente libre
    also pays the Dx toll, mirroring AT4.3: ``dx_max_price`` on the
    monthly maximum demand and ``dx_punta_price`` on the punta demand.
    The transmission cargo único is per kWh (no peak term).
    """
    if control_hours:
        peaks = [
            BillingPeak(
                "suficiencia",
                capacity_price,
                metric="coincident",
                coincident_hours=tuple(control_hours),
            )
        ]
    else:
        peaks = [
            BillingPeak(
                "suficiencia",
                capacity_price,
                months=months,
                hours=hours,
                metric="mean_top_n",
                n=n,
                working_days_only=True,
            )
        ]
    if dx_punta_price > 0.0:
        peaks.append(
            BillingPeak("dx_punta", dx_punta_price, months=months, hours=hours)
        )
    if dx_max_price > 0.0:
        peaks.append(BillingPeak("dx_max", dx_max_price))
    return peaks


@dataclass(frozen=True)
class Tariff:
    """Energy price per hour [$ / kWh], export credit and demand charges."""

    energy: tuple[float, ...]
    export_credit: tuple[float, ...] | None = None  # None → no credit
    peaks: tuple[BillingPeak, ...] = ()

    @classmethod
    def flat(
        cls,
        price: float,
        n: int,
        *,
        export_credit: float | None = None,
        peaks: Sequence[BillingPeak] = (),
    ) -> Tariff:
        """Flat energy price (e.g. BT1 with net billing)."""
        credit = None if export_credit is None else (export_credit,) * n
        return cls(energy=(price,) * n, export_credit=credit, peaks=tuple(peaks))


@dataclass(frozen=True)
class BatterySpec:
    """Behind-the-meter battery [kWh, kW, p.u.]."""

    e_max: float
    p_max: float
    eta_c: float = 0.95
    eta_d: float = 0.95
    soc_min: float = 0.1
    soc_max: float = 1.0
    soc0: float = 0.5

    @property
    def e_lo(self) -> float:
        """Lowest usable state of charge [kWh]."""
        return self.soc_min * self.e_max

    @property
    def e_hi(self) -> float:
        """Highest usable state of charge [kWh]."""
        return self.soc_max * self.e_max


@dataclass(frozen=True)
class GensetSpec:  # pylint: disable=too-many-instance-attributes
    """Backup diesel genset.

    ``fuel_cost`` [$ / kWh_e]: see :func:`fuel_cost_per_kwh` for a
    price per litre.  ``p_min`` is the minimum load [p.u. of ``p_max``]
    and ``min_run`` the minimum run [h] once started (both make the
    optimiser a MILP).  ``max_hours`` caps the run hours over the horizon;
    ``months`` / ``hours`` restrict when it may run.
    """

    p_max: float
    fuel_cost: float
    p_min: float = 0.0
    min_run: int = 1
    max_hours: float | None = None
    months: frozenset[int] = ALL_MONTHS
    hours: frozenset[int] = ALL_HOURS
    emission_factor: float = 0.0  # tCO2 / kWh_e

    def allowed(self, cal: Calendar) -> FloatArray:
        """1 where the genset may run, else 0."""
        return np.array(
            [
                1.0
                if (cal.months[t] in self.months and cal.hours[t] in self.hours)
                else 0.0
                for t in range(len(cal))
            ]
        )


def fuel_cost_per_kwh(price_per_litre: float, litres_per_kwh: float = 0.27) -> float:
    """Diesel fuel cost [$ / kWh_e] from a price per litre and a specific
    consumption (default 0.27 l/kWh, a typical small-genset value)."""
    return price_per_litre * litres_per_kwh


@dataclass
class Schedule:
    """Hourly behind-the-meter result [kW]."""

    charge: FloatArray
    discharge: FloatArray
    genset: FloatArray
    soc: FloatArray
    grid: FloatArray  # net import (negative = export)
    curtail: FloatArray = field(default_factory=lambda: np.zeros(0))

    def bill(
        self, tariff: Tariff, cal: Calendar, genset: GensetSpec | None = None
    ) -> dict[str, float]:
        """The customer's bill split into its components [$]."""
        return bill(self.grid, tariff, cal, genset=genset, genset_kw=self.genset)


def bill(
    grid: Series,
    tariff: Tariff,
    cal: Calendar,
    *,
    genset: GensetSpec | None = None,
    genset_kw: Series | None = None,
) -> dict[str, float]:
    """Bill of a net-import profile: energy, each demand charge, fuel."""
    g = np.asarray(grid, dtype=float)
    imp = np.maximum(g, 0.0)
    exp = np.maximum(-g, 0.0)
    out: dict[str, float] = {"energy": float(np.dot(imp, tariff.energy))}
    if tariff.export_credit is not None:
        out["energy"] -= float(np.dot(exp, tariff.export_credit))
    for pk in tariff.peaks:
        out[pk.name] = pk.price * pk.value(g, cal)
    if genset is not None and genset_kw is not None:
        out["fuel"] = genset.fuel_cost * float(np.sum(genset_kw))
    out["total"] = sum(out.values())
    return out


def _arrays(load: Series, pv: Series | None) -> tuple[FloatArray, FloatArray]:
    ld = np.asarray(load, dtype=float)
    pvv = np.zeros_like(ld) if pv is None else np.asarray(pv, dtype=float)
    if pvv.shape != ld.shape:
        raise ValueError("load and pv differ in length")
    return ld, pvv


def _result(
    net: FloatArray,
    ch: FloatArray,
    dis: FloatArray,
    soc: FloatArray,
    gen: FloatArray | None = None,
) -> Schedule:
    g = np.zeros_like(net) if gen is None else gen
    return Schedule(
        charge=ch,
        discharge=dis,
        genset=g,
        soc=soc,
        grid=net + ch - dis - g,
        curtail=np.zeros_like(net),
    )


def _step(bat: BatterySpec, soc: float, want: float) -> tuple[float, float, float]:
    """Apply a power request (+ charge / − discharge) within the limits;
    return (charge, discharge, new soc)."""
    if want > 0.0:
        c = min(want, bat.p_max, max(bat.e_hi - soc, 0.0) / bat.eta_c)
        return c, 0.0, soc + c * bat.eta_c
    if want < 0.0:
        d = min(-want, bat.p_max, max(soc - bat.e_lo, 0.0) * bat.eta_d)
        return 0.0, d, soc - d / bat.eta_d
    return 0.0, 0.0, soc


def _run(bat: BatterySpec, wants: Series, net: FloatArray) -> Schedule:
    n = len(net)
    ch, dis, soc_v = np.zeros(n), np.zeros(n), np.zeros(n)
    soc = bat.soc0 * bat.e_max
    for t in range(n):
        ch[t], dis[t], soc = _step(bat, soc, wants[t])
        soc_v[t] = soc
    return _result(net, ch, dis, soc_v)


def self_consumption(load: Series, pv: Series | None, bat: BatterySpec) -> Schedule:
    """Charge the PV surplus, discharge to cover the net load; never
    charges from or discharges to the grid."""
    ld, pvv = _arrays(load, pv)
    net = ld - pvv
    return _run(bat, list(-net), net)


def export_limited(
    load: Series,
    pv: Series | None,
    bat: BatterySpec,
    export_limit: float,
) -> Schedule:
    """Store only the PV above the export limit; discharge to cover the
    net load."""
    ld, pvv = _arrays(load, pv)
    net = ld - pvv
    wants = [
        (-n - export_limit) if n < -export_limit else (-n if n > 0.0 else 0.0)
        for n in net
    ]
    return _run(bat, wants, net)


def time_of_use(
    load: Series,
    pv: Series | None,
    bat: BatterySpec,
    price: Series,
    *,
    low_quantile: float = 0.25,
    high_quantile: float = 0.75,
) -> Schedule:
    """Charge at full power in the cheap hours (≤ the low quantile of the
    price), discharge to cover the net load in the dear ones (≥ the high
    quantile); the PV surplus is stored at any time."""
    ld, pvv = _arrays(load, pv)
    net = ld - pvv
    p = np.asarray(price, dtype=float)
    lo, hi = np.quantile(p, low_quantile), np.quantile(p, high_quantile)
    wants = []
    for t, n in enumerate(net):
        if n < 0.0:
            wants.append(-n)
        elif p[t] >= hi:
            wants.append(-n)
        elif p[t] <= lo:
            wants.append(bat.p_max)
        else:
            wants.append(0.0)
    return _run(bat, wants, net)


def _shave(
    net: FloatArray,
    target: float,
    inwin: FloatArray,
    bat: BatterySpec | None,
    gen: GensetSpec | None,
    allowed: FloatArray,
    recharge_cap: float,
) -> tuple[Schedule, bool]:
    """Greedy shaving at a threshold: battery first, genset for the rest;
    recharge outside the window below ``recharge_cap``."""
    n = len(net)
    ch, dis, g, soc_v = np.zeros(n), np.zeros(n), np.zeros(n), np.zeros(n)
    soc = bat.soc0 * bat.e_max if bat else 0.0
    run_left = gen.max_hours if gen and gen.max_hours is not None else np.inf
    ok = True
    for t in range(n):
        excess = net[t] - target if inwin[t] else 0.0
        if excess > 1e-9:
            if bat:
                _, dis[t], soc = _step(bat, soc, -excess)
                excess -= dis[t]
            if excess > 1e-9 and gen and allowed[t] and run_left >= 1.0:
                g[t] = min(gen.p_max, max(excess, gen.p_min * gen.p_max))
                excess -= g[t]
                run_left -= 1.0
            if excess > 1e-6:
                ok = False
        elif bat and not inwin[t]:
            room = recharge_cap - net[t]
            if room > 0.0:
                ch[t], _, soc = _step(bat, soc, room)
        soc_v[t] = soc
    return _result(net, ch, dis, soc_v, g), ok


def peak_shave(  # pylint: disable=too-many-arguments,too-many-locals
    load: Series,
    pv: Series | None,
    cal: Calendar,
    peak: BillingPeak,
    *,
    battery: BatterySpec | None = None,
    genset: GensetSpec | None = None,
    recharge_cap: float | None = None,
    tol: float = 1e-3,
) -> Schedule:
    """Rule-based shaving of one billing peak.

    Finds by bisection the lowest net-import threshold that the battery
    (discharging in the window, recharging outside it below
    ``recharge_cap`` — default: the threshold itself, so the recharge
    never sets a new all-hours peak) and then the genset (covering what
    the battery cannot, within its allowed hours and ``max_hours``) can
    hold in every window hour.  The window is the peak's own: a
    ``cliente_libre`` battery targets the control hours even when the
    customer's own peak lies elsewhere.
    """
    if battery is None and genset is None:
        raise ValueError("peak_shave needs a battery, a genset or both")
    ld, pvv = _arrays(load, pv)
    net = ld - pvv
    inwin = np.zeros(len(net))
    inwin[peak.window(cal)] = 1.0
    allowed = genset.allowed(cal) if genset else np.zeros(len(net))
    hi = float(max(net.max(), 0.0))
    lo = 0.0
    best, _ = _shave(net, hi, inwin, battery, genset, allowed, recharge_cap or hi)
    while hi - lo > tol:
        mid = 0.5 * (lo + hi)
        sch, ok = _shave(
            net,
            mid,
            inwin,
            battery,
            genset,
            allowed,
            recharge_cap if recharge_cap is not None else max(mid, 0.0),
        )
        if ok:
            hi, best = mid, sch
        else:
            lo = mid
    return best


@dataclass
class _Lp:
    """Column / row builder for the per-customer MILP."""

    n_cols: int = 0
    cost: list[float] = field(default_factory=list)
    lb: list[float] = field(default_factory=list)
    ub: list[float] = field(default_factory=list)
    integ: list[int] = field(default_factory=list)
    rows: list[dict[int, float]] = field(default_factory=list)
    rlo: list[float] = field(default_factory=list)
    rhi: list[float] = field(default_factory=list)

    def cols(
        self, n: int, lb: float, ub: float, cost: Any = 0.0, integer: bool = False
    ) -> list[int]:
        """Add ``n`` columns, return their indices."""
        c = np.broadcast_to(np.asarray(cost, dtype=float), (n,))
        idx = list(range(self.n_cols, self.n_cols + n))
        self.n_cols += n
        self.cost += list(c)
        self.lb += [lb] * n
        self.ub += [ub] * n
        self.integ += [1 if integer else 0] * n
        return idx

    def row(self, terms: dict[int, float], lo: float, hi: float) -> None:
        """Add the row ``lo ≤ Σ terms ≤ hi``."""
        self.rows.append(terms)
        self.rlo.append(lo)
        self.rhi.append(hi)

    def solve(self) -> FloatArray:
        """Solve with scipy's HiGHS MILP; raise on failure."""
        a = sparse.lil_matrix((len(self.rows), self.n_cols))
        for i, terms in enumerate(self.rows):
            for j, v in terms.items():
                a[i, j] = v
        res = optimize.milp(
            c=np.asarray(self.cost),
            constraints=optimize.LinearConstraint(a.tocsr(), self.rlo, self.rhi),
            integrality=np.asarray(self.integ),
            bounds=optimize.Bounds(self.lb, self.ub),
        )
        if res.x is None:
            raise RuntimeError(f"customer optimisation failed: {res.message}")
        return np.asarray(res.x, dtype=float)


def optimal_under_tariff(  # pylint: disable=too-many-arguments,too-many-locals,too-many-statements
    load: Series,
    pv: Series | None,
    cal: Calendar,
    tariff: Tariff,
    *,
    battery: BatterySpec | None = None,
    genset: GensetSpec | None = None,
    export_limit: float | None = None,
    cyclic: bool = True,
) -> Schedule:
    """Customer-optimal battery / genset schedule under a tariff.

    Minimises energy + demand charges + genset fuel over the horizon
    (LP; a MILP when the genset has ``p_min`` > 0 or ``min_run`` > 1).
    ``cyclic`` ends the battery at its initial state of charge.  This is
    the customer's optimum, not the system's: gtopt receives it as a
    fixed schedule.
    """
    ld, pvv = _arrays(load, pv)
    n = len(ld)
    if len(cal) != n:
        raise ValueError("calendar and load differ in length")
    lp = _Lp()
    credit = tariff.export_credit or (0.0,) * n
    imp = lp.cols(n, 0.0, np.inf, tariff.energy)
    exp = lp.cols(
        n, 0.0, np.inf if export_limit is None else export_limit, [-c for c in credit]
    )
    curt = lp.cols(n, 0.0, np.inf)
    ch = dis = soc = gen = None
    if battery:
        ch = lp.cols(n, 0.0, battery.p_max)
        dis = lp.cols(n, 0.0, battery.p_max)
        soc = lp.cols(n, battery.e_lo, battery.e_hi)
    if genset:
        allowed = genset.allowed(cal)
        gen = lp.cols(n, 0.0, genset.p_max, genset.fuel_cost)
        milp = genset.p_min > 0.0 or genset.min_run > 1
        if milp:
            on = lp.cols(n, 0.0, 1.0, integer=True)
            start = lp.cols(n, 0.0, 1.0)
            for t in range(n):
                lp.row({gen[t]: 1.0, on[t]: -genset.p_max * allowed[t]}, -np.inf, 0.0)
                lp.row({gen[t]: 1.0, on[t]: -genset.p_min * genset.p_max}, 0.0, np.inf)
                prev = {on[t - 1]: 1.0} if t > 0 else {}
                lp.row({start[t]: 1.0, on[t]: -1.0, **prev}, 0.0, np.inf)
                for k in range(t, min(n, t + genset.min_run)):
                    lp.row({on[k]: 1.0, start[t]: -1.0}, 0.0, np.inf)
            run = dict.fromkeys(on, 1.0)
        else:
            for t in range(n):
                if not allowed[t]:
                    lp.ub[gen[t]] = 0.0
            run = {g: 1.0 / genset.p_max for g in gen} if genset.p_max > 0 else {}
        if genset.max_hours is not None and run:
            lp.row(run, -np.inf, genset.max_hours)
    for t in range(n):
        # imp − exp − ch + dis + gen + pv − curt = load
        terms = {imp[t]: 1.0, exp[t]: -1.0, curt[t]: -1.0}
        if battery and ch and dis:
            terms[ch[t]] = -1.0
            terms[dis[t]] = 1.0
        if gen:
            terms[gen[t]] = 1.0
        lp.row(terms, ld[t] - pvv[t], ld[t] - pvv[t])
        lp.ub[curt[t]] = pvv[t]
        if battery and ch and dis and soc:
            prev_soc = {soc[t - 1]: -1.0} if t > 0 else {}
            e0 = battery.soc0 * battery.e_max if t == 0 else 0.0
            lp.row(
                {
                    soc[t]: 1.0,
                    ch[t]: -battery.eta_c,
                    dis[t]: 1.0 / battery.eta_d,
                    **prev_soc,
                },
                e0,
                e0,
            )
    if battery and soc and cyclic:
        lp.row({soc[n - 1]: 1.0}, battery.soc0 * battery.e_max, np.inf)
    for pk in tariff.peaks:
        w = pk.window(cal)
        if not w:
            continue
        if pk.metric == "max":
            d = lp.cols(1, 0.0, np.inf, pk.price)[0]
            for t in w:
                lp.row({d: 1.0, imp[t]: -1.0}, 0.0, np.inf)
        elif pk.metric == "coincident":
            for t in w:
                lp.cost[imp[t]] += pk.price / len(w)
        else:  # mean_top_n: k·u + Σ s_t, s_t ≥ imp_t − u
            k = min(pk.n, len(w))
            u = lp.cols(1, 0.0, np.inf, pk.price)[0]
            s = lp.cols(len(w), 0.0, np.inf, pk.price / k)
            for j, t in enumerate(w):
                lp.row({s[j]: 1.0, u: 1.0, imp[t]: -1.0}, 0.0, np.inf)
    x = lp.solve()

    def take(idx: list[int] | None) -> FloatArray:
        return np.zeros(n) if idx is None else x[idx]

    return Schedule(
        charge=take(ch),
        discharge=take(dis),
        genset=take(gen),
        soc=take(soc),
        grid=take(imp) - take(exp),
        curtail=take(curt),
    )


def payback_years(
    savings_per_month: float, capex: float, *, opex_per_year: float = 0.0
) -> float:
    """Simple payback [years] of a battery / genset from its monthly bill
    saving; ``inf`` when it never pays back."""
    net = 12.0 * savings_per_month - opex_per_year
    return capex / net if net > 0.0 else float("inf")
