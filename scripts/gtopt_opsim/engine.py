# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The engine interface: snapshot in -> set points / bands / prices out.

This is the boundary a real SCADA/EMS crosses (internal sub-hourly
dispatch analysis, section 7): the simulator plays the field side,
the engine (``gtopt_sced`` or a stub) the dispatch side.

* :class:`EngineSnapshot` -- measured state at a time stamp: demand,
  available renewable power, unit MW / status, ACE, frequency, line
  status, plus forecasts over the look-ahead.  ``to_sced()`` returns the
  ``gtopt_sced.adapters.Snapshot`` of the same measurements.
* :class:`EngineResult` -- binding set points [MW], regulation bands
  [MW], prices [$/MWh], participation factors, AGC regulation moves.
* :class:`DispatchEngine` -- ``dispatch(snapshot)`` (SCED, every 1/5/15
  min) and ``regulate(snapshot)`` (1-min AGC: ``snapshot.need_mw`` to be
  allocated around ``snapshot.base``).
* :class:`EngineAdapter` -- calls the engine under a deadline; a call
  that fails, is not optimal or arrives late is a *miss* and the
  simulator applies the fallback.

Stub engines (no LP solver):

* :class:`MeritOrderEngine` -- look-ahead economic dispatch by lambda
  iteration on quadratic costs, ramp limits over the period, regulation
  headroom kept, forecast corrected by the measured error (persist);
* :class:`ParticipationEngine` -- classic participation-factor
  redispatch of the forecast net-load change.
"""

from __future__ import annotations

import math
import time
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from typing import Any, Protocol

from gtopt_opsim.config import EngineOptions, UnitSpec

_EPS = 1e-9


@dataclass(slots=True)
class EngineSnapshot:
    """Measured state handed to the engine."""

    time_s: float
    minute: float  # minutes from the case / day origin (gtopt_sced clock)
    period_s: float
    demand: dict[str, float] = field(default_factory=dict)
    gen_avail: dict[str, float] = field(default_factory=dict)
    gen_mw: dict[str, float] = field(default_factory=dict)
    status: dict[str, float] = field(default_factory=dict)
    ace: dict[str, float] = field(default_factory=dict)
    frequency_hz: float = math.nan
    line_status: dict[str, float] = field(default_factory=dict)
    #: name -> forecast at time_s + k * forecast_step_s, k = 0..n
    forecast: dict[str, list[float]] = field(default_factory=dict)
    forecast_step_s: float = 0.0
    need_mw: float = 0.0  # regulate(): generation change asked [MW]
    base: dict[str, float] = field(default_factory=dict)  # regulate(): base points
    reg_up: dict[str, float] = field(default_factory=dict)
    reg_down: dict[str, float] = field(default_factory=dict)
    prices: dict[str, float] = field(default_factory=dict)

    def ace_total(self) -> float:
        """Sum of the measured ACE values [MW] (> 0 = over-generation)."""
        return float(sum(self.ace.values()))

    def forecast_at(self, name: str, dt_s: float) -> float:
        """Forecast of ``name`` ``dt_s`` after the snapshot (linear)."""
        vals = self.forecast[name]
        if self.forecast_step_s <= 0.0 or len(vals) == 1:
            return vals[0]
        x = min(max(dt_s / self.forecast_step_s, 0.0), len(vals) - 1.0)
        k = min(int(x), len(vals) - 2)
        return vals[k] + (x - k) * (vals[k + 1] - vals[k])

    def to_sced(self, offers: dict[str, float] | None = None) -> Any:
        """The same measurements as a ``gtopt_sced.snapshot.Snapshot``.

        The engine's input type (design doc section 6.1) when
        ``gtopt_sced`` is importable, else the equivalent JSON ``dict``
        (``Snapshot.to_json`` form).  ``offers`` [$/MWh] go to ``offer``.
        """
        payload: dict[str, Any] = {
            "minute": self.minute,
            "demand": dict(self.demand),
            "gen_avail": dict(self.gen_avail),
            "gen_mw": dict(self.gen_mw),
            "status": dict(self.status),
            "offer": dict(offers or {}),
            "ace": dict(self.ace),
        }
        try:
            from gtopt_sced.snapshot import Snapshot
        except ImportError:
            return payload
        return Snapshot(**payload)


@dataclass(slots=True)
class EngineResult:
    """What the engine returns."""

    setpoints: dict[str, float] = field(default_factory=dict)
    reg_up: dict[str, float] = field(default_factory=dict)
    reg_down: dict[str, float] = field(default_factory=dict)
    prices: dict[str, float] = field(default_factory=dict)  # bus -> $/MWh
    pf: dict[str, float] = field(default_factory=dict)
    regulation: dict[str, float] = field(default_factory=dict)  # regulate()
    status: str = "optimal"
    info: dict[str, Any] = field(default_factory=dict)


class DispatchEngine(Protocol):
    """A dispatch engine driven by the simulator."""

    name: str

    def dispatch(self, snap: EngineSnapshot) -> EngineResult:
        """Binding set points for the next period."""

    def regulate(self, snap: EngineSnapshot) -> EngineResult:
        """AGC moves (``regulation``) for ``snap.need_mw``."""


# ── allocation helpers ───────────────────────────────────────────────


def allocate_pro_rata(
    need: float, weights: dict[str, float], up: dict[str, float], down: dict[str, float]
) -> dict[str, float]:
    """Split ``need`` by ``weights`` within ``-down <= x <= up``.

    Water filling: units at a limit are clipped and the remainder is
    redistributed over the others.  Returns the moves (sum = need unless
    every unit saturates).
    """
    sign = 1.0 if need >= 0.0 else -1.0
    caps = {k: max(0.0, (up if sign > 0 else down).get(k, 0.0)) for k in weights}
    moves = dict.fromkeys(weights, 0.0)
    active = [k for k, w in weights.items() if w > 0.0 and caps[k] > _EPS]
    left = abs(need)
    while left > _EPS and active:
        total = sum(weights[k] for k in active)
        share = {k: left * weights[k] / total for k in active}
        clipped = [k for k in active if share[k] >= caps[k] - _EPS]
        if not clipped:
            for k in active:
                moves[k] += sign * share[k]
            break
        for k in clipped:
            moves[k] += sign * caps[k]
            left -= caps[k]
            caps[k] = 0.0
        active = [k for k in active if caps[k] > _EPS]
    return moves


def allocate_merit(
    need: float, costs: dict[str, float], up: dict[str, float], down: dict[str, float]
) -> dict[str, float]:
    """Fill ``need`` in merit order (raise cheapest first, lower dearest first)."""
    sign = 1.0 if need >= 0.0 else -1.0
    moves = dict.fromkeys(costs, 0.0)
    left = abs(need)
    for k in sorted(costs, key=lambda k: (sign * costs[k], k)):
        if left <= _EPS:
            break
        take = min(max(0.0, (up if sign > 0 else down).get(k, 0.0)), left)
        moves[k] = sign * take
        left -= take
    return moves


@dataclass(slots=True)
class EdUnit:
    """A unit in the economic dispatch: cost b + 2 c p in [lo, hi]."""

    name: str
    b: float
    c: float
    lo: float
    hi: float

    def at(self, lam: float) -> float:
        """Output at the marginal price ``lam``."""
        if self.c > _EPS:
            return min(self.hi, max(self.lo, (lam - self.b) / (2.0 * self.c)))
        return self.hi if lam > self.b else self.lo


def economic_dispatch(
    units: Sequence[EdUnit], target: float
) -> tuple[dict[str, float], float]:
    """Least-cost outputs meeting ``target`` and the marginal price.

    Lambda iteration (bisection) on the convex quadratic costs; units
    with linear costs are step functions of lambda, so the residual at
    the bracketing prices is split over the units that change between
    them -- exact for any mix.  A target outside the joint range is
    clipped (all at ``lo`` / ``hi``); the price is then the marginal
    cost at that bound.
    """
    if not units:
        return {}, math.nan
    lo_total = sum(u.lo for u in units)
    hi_total = sum(u.hi for u in units)
    if target <= lo_total + _EPS:
        lam = min(u.b + 2.0 * u.c * u.lo for u in units)
        return {u.name: u.lo for u in units}, lam
    if target >= hi_total - _EPS:
        lam = max(u.b + 2.0 * u.c * u.hi for u in units)
        return {u.name: u.hi for u in units}, lam
    lam_lo = min(u.b + 2.0 * u.c * u.lo for u in units) - 1.0
    lam_hi = max(u.b + 2.0 * u.c * u.hi for u in units) + 1.0
    for _ in range(200):
        mid = 0.5 * (lam_lo + lam_hi)
        if sum(u.at(mid) for u in units) < target:
            lam_lo = mid
        else:
            lam_hi = mid
        if lam_hi - lam_lo < 1e-9:
            break
    p_lo = {u.name: u.at(lam_lo) for u in units}
    p_hi = {u.name: u.at(lam_hi) for u in units}
    gap = {k: p_hi[k] - p_lo[k] for k in p_lo}
    span = sum(gap.values())
    resid = target - sum(p_lo.values())
    out = {k: p_lo[k] + (resid * gap[k] / span if span > _EPS else 0.0) for k in p_lo}
    return out, 0.5 * (lam_lo + lam_hi)


# ── stub engines ─────────────────────────────────────────────────────


class _StubBase:
    """Shared plumbing of the stub engines."""

    name = "stub"

    def __init__(self, units: list[UnitSpec], opts: EngineOptions) -> None:
        """The engine's own copy of the unit data (its 'model')."""
        self.units = {u.name: u for u in units}
        self.opts = opts

    def _online(self, snap: EngineSnapshot) -> list[UnitSpec]:
        return [
            u
            for u in self.units.values()
            if not u.renewable and snap.status.get(u.name, 1.0) > 0.5
        ]

    def _forecast(self, snap: EngineSnapshot, name: str, measured: float) -> float:
        """Forecast at the end of the period, corrected by the measured error."""
        if name not in snap.forecast:
            return measured
        fc = snap.forecast_at(name, snap.period_s)
        if self.opts.forecast_correction == "persist":
            fc += measured - snap.forecast_at(name, 0.0)
        return max(fc, 0.0)

    def net_load_target(self, snap: EngineSnapshot) -> tuple[float, dict[str, float]]:
        """Conventional generation needed at the period end and renewable caps."""
        demand = sum(self._forecast(snap, d, v) for d, v in snap.demand.items())
        ren = {
            u.name: self._forecast(snap, u.name, snap.gen_avail.get(u.name, 0.0))
            for u in self.units.values()
            if u.renewable and snap.status.get(u.name, 1.0) > 0.5
        }
        target = demand - sum(ren.values())
        if self.opts.ace_correction:
            # Over-generation now (ACE > 0) is generation the target must shed
            # (part of the measured output is governor / AGC response).
            target -= snap.ace_total()
        return target, ren

    def bands(self, setpoints: dict[str, float]) -> tuple[dict[str, float], ...]:
        """Regulation bands available around the set points."""
        up, dn = {}, {}
        for name, p in setpoints.items():
            u = self.units[name]
            # A unit at zero regulates only if it may run at zero (pmin = 0).
            if u.renewable or not u.agc or (p <= _EPS and u.pmin > 0.0):
                up[name] = dn[name] = 0.0
                continue
            up[name] = max(0.0, min(u.reg_up, u.pmax - p))
            dn[name] = max(0.0, min(u.reg_down, p - u.pmin))
        return up, dn

    def regulate(self, snap: EngineSnapshot) -> EngineResult:
        """1-min AGC: allocate ``need_mw`` inside the bands (pf or merit)."""
        names = [n for n in snap.base if snap.status.get(n, 1.0) > 0.5]
        up = {n: snap.reg_up.get(n, 0.0) for n in names}
        dn = {n: snap.reg_down.get(n, 0.0) for n in names}
        if self.name == "merit":
            costs = {n: self.units[n].marginal_cost(snap.base[n]) for n in names}
            moves = allocate_merit(snap.need_mw, costs, up, dn)
        else:
            pf = {n: self.units[n].pf for n in names}
            moves = allocate_pro_rata(snap.need_mw, pf, up, dn)
        return EngineResult(regulation=moves)

    def _finish(
        self,
        snap: EngineSnapshot,
        conv: dict[str, float],
        ren: dict[str, float],
        price: float,
    ) -> EngineResult:
        setpoints = dict(conv)
        for u in self.units.values():
            if u.renewable:
                setpoints[u.name] = ren.get(u.name, 0.0)
            elif u.name not in setpoints:
                setpoints[u.name] = 0.0
        up, dn = self.bands(setpoints)
        for name in setpoints:
            if snap.status.get(name, 1.0) <= 0.5:  # out of service: no band
                up[name] = dn[name] = 0.0
        buses = sorted({u.bus for u in self.units.values()})
        return EngineResult(
            setpoints=setpoints,
            reg_up=up,
            reg_down=dn,
            prices=dict.fromkeys(buses, price),
            pf={u.name: u.pf for u in self.units.values() if u.agc},
        )

    def _limits(self, u: UnitSpec, snap: EngineSnapshot) -> tuple[float, float]:
        p = snap.gen_mw.get(u.name, u.pmin)
        minutes = snap.period_s / 60.0
        lo = max(u.pmin, p - u.ramp_down * minutes)
        hi = min(u.pmax, p + u.ramp_up * minutes)
        if self.opts.reserve_headroom and u.agc:
            # Units that may go to zero (pmin = 0) get no regulation-down floor.
            floor = u.pmin + u.reg_down if u.pmin > 0.0 else 0.0
            lo2, hi2 = max(lo, floor), min(hi, u.pmax - u.reg_up)
            if lo2 <= hi2:
                lo, hi = lo2, hi2
        return lo, max(lo, hi)


class MeritOrderEngine(_StubBase):
    """Look-ahead economic dispatch (no LP solver)."""

    name = "merit"

    def dispatch(self, snap: EngineSnapshot) -> EngineResult:
        """Set points for the end of the next period."""
        target, ren = self.net_load_target(snap)
        ed = []
        for u in self._online(snap):
            lo, hi = self._limits(u, snap)
            ed.append(EdUnit(u.name, u.cost[1], u.cost[2], lo, hi))
        lo_total = sum(e.lo for e in ed)
        curtailed = False
        if target < lo_total and ren:
            # Minimum generation: curtail the renewables pro rata.
            total = sum(ren.values())
            scale = max(0.0, (total - (lo_total - target)) / total) if total else 0.0
            ren = {k: v * scale for k, v in ren.items()}
            target, curtailed = lo_total, True
        conv, price = economic_dispatch(ed, target)
        # A cap at pmax means "not curtailed".
        caps = ren if curtailed else {k: self.units[k].pmax for k in ren}
        return self._finish(snap, conv, caps, price)


class ParticipationEngine(_StubBase):
    """Participation-factor redispatch of the net-load change."""

    name = "participation"

    def dispatch(self, snap: EngineSnapshot) -> EngineResult:
        """Move every online unit by its share of the net-load change."""
        target, _ren = self.net_load_target(snap)
        online = self._online(snap)
        now = {u.name: snap.gen_mw.get(u.name, u.pmin) for u in online}
        up, dn = {}, {}
        for u in online:
            lo, hi = self._limits(u, snap)
            up[u.name] = hi - now[u.name]
            dn[u.name] = now[u.name] - lo
        moves = allocate_pro_rata(
            target - sum(now.values()), {u.name: u.pf for u in online}, up, dn
        )
        conv = {k: now[k] + moves[k] for k in now}
        caps = {u.name: u.pmax for u in self.units.values() if u.renewable}
        return self._finish(snap, conv, caps, math.nan)


def make_stub(
    kind: str, units: list[UnitSpec], opts: EngineOptions
) -> MeritOrderEngine | ParticipationEngine:
    """Stub engine by name (``merit`` | ``participation``)."""
    if kind == "merit":
        return MeritOrderEngine(units, opts)
    if kind == "participation":
        return ParticipationEngine(units, opts)
    raise ValueError(f"unknown stub engine {kind!r}")


# ── deadline adapter ─────────────────────────────────────────────────


@dataclass(slots=True)
class CallRecord:
    """One engine call as seen by the field side."""

    time_s: float
    kind: str  # dispatch | regulate
    status: str
    wall_s: float  # measured wall-clock time
    latency_s: float  # latency used by the simulation (fixed or measured)
    deadline_s: float
    missed: bool
    error: str = ""
    result: EngineResult | None = None

    @property
    def available_at(self) -> float:
        """Simulation time when the result (or the miss) is known."""
        return self.time_s + min(self.latency_s, self.deadline_s)


class EngineAdapter:
    """Calls an engine under a deadline and records every call."""

    def __init__(
        self,
        engine: DispatchEngine,
        opts: EngineOptions,
        clock: Callable[[], float] = time.perf_counter,
    ) -> None:
        """Wrap ``engine``; ``clock`` is injectable for tests."""
        self.engine = engine
        self.opts = opts
        self.clock = clock
        self.records: list[CallRecord] = []

    def call(
        self,
        kind: str,
        snap: EngineSnapshot,
        *,
        deadline_s: float | None = None,
        forced_failure: str = "",
    ) -> CallRecord:
        """Call ``engine.<kind>(snap)``; never raises."""
        deadline = self.opts.deadline_s if deadline_s is None else deadline_s
        tic = self.clock()
        result: EngineResult | None = None
        error = forced_failure
        status = "error"
        if not forced_failure:
            try:
                fn = (
                    self.engine.dispatch if kind == "dispatch" else self.engine.regulate
                )
                result = fn(snap)
                status = result.status
            except Exception as exc:  # pylint: disable=broad-exception-caught  # noqa: BLE001 - any failure is a miss
                error = f"{type(exc).__name__}: {exc}"
        wall = self.clock() - tic
        latency = wall if self.opts.latency == "measured" else self.opts.latency_s
        missed = bool(error) or status != "optimal" or latency > deadline
        if latency > deadline and not error:
            error = f"deadline {deadline:g} s missed ({latency:.3g} s)"
        rec = CallRecord(
            time_s=snap.time_s,
            kind=kind,
            status=status,
            wall_s=wall,
            latency_s=latency,
            deadline_s=deadline,
            missed=missed,
            error=error,
            result=None if missed else result,
        )
        self.records.append(rec)
        return rec
