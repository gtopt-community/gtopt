# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""1-minute optimal AGC around the SCED base points.

The regime below 5 min is not a market: no new offers, no prices are
formed.  Each minute the area imbalance (ACE, or a measured net-load
deviation) is allocated to the units inside their regulation bands
around the SCED base point, limited by ramp [MW/min] x interval:

    min  sum_i k_i * dp_i        s.t.  sum_i dp_i = need,
         lo_i <= dp_i <= hi_i,  sign(dp_i) = sign(need)

with ``k_i = offer_i - price_i`` (the unit's incremental cost net of the
last SCED price at its bus; at one price per area it is the merit order
of the offers).  Moves share the sign of the need: AGC does not
re-dispatch one unit against another -- that is the SCED's job.  This
LP has one coupling row, so the greedy merit-order fill is its exact
optimum (a fractional knapsack) -- no solver, O(n log n), deterministic
latency.  ``participation`` mode instead splits the
need pro rata to fixed participation factors (classic AGC), clipping at
the limits and redistributing the remainder.
"""

from __future__ import annotations

import csv
import math
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field, replace
from pathlib import Path

MODES = ("economic", "participation")
AREA = "__area__"  # pseudo-unit row of the area totals
_EPS = 1e-9


@dataclass(slots=True)
class AgcUnit:
    """One regulating unit at the start of a 1-min step."""

    name: str
    base: float  # SCED base point for this minute [MW]
    current: float  # present output [MW]
    reg_up: float  # regulation band above the base [MW]
    reg_down: float  # regulation band below the base [MW]
    ramp: float  # ramp rate [MW/min], both directions
    offer: float = 0.0  # incremental cost / energy offer [$/MWh]
    price: float = 0.0  # last SCED price at the unit's bus [$/MWh]
    pf: float = 1.0  # participation factor (participation mode)
    pmin: float = 0.0
    pmax: float = math.inf
    online: bool = True  # offline units do not regulate

    def limits(self, minutes: float) -> tuple[float, float]:
        """Admissible move ``(lo, hi)`` from ``current`` [MW].

        The new output must lie in the regulation band around the base
        point (within ``pmin``/``pmax``) and within one ramp step of the
        present output.  When the band is out of reach (the base point
        moved faster than the unit can follow) the move is pinned to the
        full ramp towards the band, so ``lo`` and ``hi`` may share a sign:
        that part of the move is mandatory.
        """
        if not self.online:
            return 0.0, 0.0
        step = self.ramp * minutes
        band_lo = max(self.base - self.reg_down, self.pmin)
        band_hi = min(self.base + self.reg_up, self.pmax)
        if self.current + step < band_lo:
            return step, step
        if self.current - step > band_hi:
            return -step, -step
        lo = max(band_lo, self.current - step) - self.current
        hi = min(band_hi, self.current + step) - self.current
        return lo, max(lo, hi)


@dataclass(slots=True)
class AgcResult:
    """Moves of one AGC step."""

    moves: dict[str, float] = field(default_factory=dict)
    unserved: float = 0.0  # need that no unit could take [MW] (signed)
    cost: float = 0.0  # sum k_i dp_i * minutes / 60 [$]

    def setpoints(self, units: Iterable[AgcUnit]) -> dict[str, float]:
        """New outputs ``current + move``."""
        return {u.name: u.current + self.moves.get(u.name, 0.0) for u in units}


def _economic(
    units: Sequence[AgcUnit], need: float, caps: dict[str, float]
) -> dict[str, float]:
    sign = 1.0 if need >= 0.0 else -1.0
    # Raising: cheapest net cost first; lowering: most expensive first.
    order = sorted(units, key=lambda u: sign * (u.offer - u.price))
    left = abs(need)
    moves = {u.name: 0.0 for u in units}
    for u in order:
        if left <= _EPS:
            break
        take = min(caps[u.name], left)
        moves[u.name] = sign * take
        left -= take
    return moves


def _participation(
    units: Sequence[AgcUnit], need: float, caps: dict[str, float]
) -> dict[str, float]:
    sign = 1.0 if need >= 0.0 else -1.0
    caps = dict(caps)
    moves = {u.name: 0.0 for u in units}
    active = [u for u in units if u.pf > 0.0 and caps[u.name] > _EPS]
    left = abs(need)
    while left > _EPS and active:
        total_pf = sum(u.pf for u in active)
        share = {u.name: left * u.pf / total_pf for u in active}
        clipped = [u for u in active if share[u.name] >= caps[u.name] - _EPS]
        if not clipped:
            for u in active:
                moves[u.name] += sign * share[u.name]
            left = 0.0
            break
        for u in clipped:
            moves[u.name] += sign * caps[u.name]
            left -= caps[u.name]
            caps[u.name] = 0.0
        active = [u for u in active if caps[u.name] > _EPS]
    return moves


def allocate(
    units: Sequence[AgcUnit],
    need: float,
    minutes: float = 1.0,
    mode: str = "economic",
) -> AgcResult:
    """Allocate a generation change ``need`` [MW] (> 0 raise) for one step."""
    if mode not in MODES:
        raise ValueError(f"unknown AGC mode {mode!r} ({' | '.join(MODES)})")
    if minutes <= 0.0:
        raise ValueError("AGC step must be positive")
    names = [u.name for u in units]
    if len(set(names)) != len(names):
        raise ValueError("duplicate unit names")
    # Mandatory part first (the move closest to zero in [lo, hi]), then
    # the remaining need inside the rest of the range, same sign only.
    forced: dict[str, float] = {}
    caps: dict[str, float] = {}
    for u in units:
        lo, hi = u.limits(minutes)
        forced[u.name] = min(max(0.0, lo), hi)
    rest = need - sum(forced.values())
    for u in units:
        lo, hi = u.limits(minutes)
        caps[u.name] = hi - forced[u.name] if rest >= 0.0 else forced[u.name] - lo
    extra = (_economic if mode == "economic" else _participation)(units, rest, caps)
    moves = {u.name: forced[u.name] + extra[u.name] for u in units}
    done = sum(moves.values())
    cost = sum((u.offer - u.price) * moves[u.name] for u in units) * minutes / 60.0
    return AgcResult(moves=moves, unserved=need - done, cost=cost)


def base_point(
    t_min: float, starts: Sequence[float], values: Sequence[float], profile: str
) -> float:
    """SCED base point at ``t_min`` from interval starts / setpoints.

    ``step`` holds each binding setpoint over its interval; ``ramp``
    moves linearly from one setpoint to the next across the interval
    (the ramping base point of CAISO / PJM dispatch instructions).
    """
    if not starts:
        raise ValueError("no SCED intervals")
    k = max(0, min(len(starts) - 1, _last_le(starts, t_min)))
    if profile == "step" or k == len(starts) - 1:
        return float(values[k])
    if profile != "ramp":
        raise ValueError(f"unknown base profile {profile!r} (step | ramp)")
    span = starts[k + 1] - starts[k]
    frac = min(1.0, max(0.0, (t_min - starts[k]) / span))
    return float(values[k] + frac * (values[k + 1] - values[k]))


def _last_le(xs: Sequence[float], x: float) -> int:
    idx = -1
    for i, v in enumerate(xs):
        if v <= x + _EPS:
            idx = i
    return idx


def run_series(
    units: Sequence[AgcUnit],
    base: dict[str, tuple[list[float], list[float]]],
    prices: dict[str, tuple[list[float], list[float]]],
    needs: Sequence[tuple[float, float]],
    *,
    minutes: float = 1.0,
    mode: str = "economic",
    profile: str = "ramp",
) -> list[dict[str, float | str]]:
    """Chain AGC steps over ``needs`` = ``[(minute, need_mw), ...]``.

    ``base[name] = (starts, setpoints)`` and ``prices[name] = (starts,
    price)`` come from the SCED binding intervals.  Each step starts
    from the previous step's setpoints.  Returns one row per (minute,
    unit) plus an :data:`AREA` row with the need, the unserved part and
    the cost.  A unit whose base point is zero is treated as offline.
    """
    state = {u.name: u for u in units}
    rows: list[dict[str, float | str]] = []
    for t, need_mw in needs:
        step_units = []
        for u in state.values():
            starts, vals = base[u.name]
            bp = base_point(t, starts, vals, profile)
            pstarts, pvals = prices.get(u.name, ([t], [u.price]))
            pr = base_point(t, pstarts, pvals, "step")
            # A unit with a zero base point is offline in the SCED.
            step_units.append(replace(u, base=bp, price=pr, online=bp > _EPS))
        res = allocate(step_units, need_mw, minutes, mode)
        nan = math.nan
        for u in step_units:
            new = u.current + res.moves[u.name]
            rows.append(
                {
                    "minute": t,
                    "unit": u.name,
                    "base": u.base,
                    "setpoint": new,
                    "regulation": new - u.base,
                    "price": u.price,
                    "need": nan,
                    "unserved": nan,
                    "cost": nan,
                }
            )
            state[u.name] = replace(u, current=new)
        rows.append(
            {
                "minute": t,
                "unit": AREA,
                "base": nan,
                "setpoint": nan,
                "regulation": nan,
                "price": nan,
                "need": need_mw,
                "unserved": res.unserved,
                "cost": res.cost,
            }
        )
    return rows


def read_units(path: str | Path) -> list[AgcUnit]:
    """Units CSV: ``name,reg_up,reg_down,ramp_mw_min[,offer,pf,pmin,pmax]``."""
    out = []
    with Path(path).open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):

            def num(key: str, default: float, row: dict[str, str] = row) -> float:
                text = (row.get(key) or "").strip()
                return float(text) if text else default

            out.append(
                AgcUnit(
                    name=row["name"].strip(),
                    base=0.0,
                    current=0.0,
                    reg_up=num("reg_up", 0.0),
                    reg_down=num("reg_down", 0.0),
                    ramp=num("ramp_mw_min", math.inf),
                    offer=num("offer", 0.0),
                    pf=num("pf", 1.0),
                    pmin=num("pmin", 0.0),
                    pmax=num("pmax", math.inf),
                )
            )
    return out


def units_from_dispatch(
    base_points: dict[str, float],
    bands: dict[str, tuple[float, float]],
    ramps: dict[str, float],
    offers: dict[str, float],
    price: dict[str, float] | float,
    current: dict[str, float] | None = None,
) -> list[AgcUnit]:
    """AGC units from a SCED result (``DispatchResult`` fields).

    ``bands[name] = (up, down)`` [MW], ``ramps`` [MW/min], ``offers``
    [$/MWh], ``price`` the last SCED price per unit or one area price,
    ``current`` the telemetered outputs (default: the base points).
    Units without a band do not regulate.
    """
    out = []
    for name, base in sorted(base_points.items()):
        up, down = bands.get(name, (0.0, 0.0))
        out.append(
            AgcUnit(
                name=name,
                base=base,
                current=(current or {}).get(name, base),
                reg_up=up,
                reg_down=down,
                ramp=ramps.get(name, math.inf),
                offer=offers.get(name, 0.0),
                price=price.get(name, 0.0) if isinstance(price, dict) else price,
                online=up > _EPS or down > _EPS,
            )
        )
    return out
