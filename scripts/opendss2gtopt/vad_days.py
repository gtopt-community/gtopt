# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Representative days for the VAD typical-day mode (duration curves).

Selects ``N`` representative days and their weights [days/yr] from a
year of hourly series (one column per customer class, or load and PV)
so that the weighted days reproduce the **duration curve** of every
series -- the optimisation-based selection of Poncelet, Hoeschle,
Delarue, Virag and D'haeseleer (IEEE TPWRS 32(3):1936-1948, 2017,
doi:10.1109/TPWRS.2016.2596803).  Each series' range is cut into ``B``
levels ``x_b``; ``L_{s,b}`` is the share of the year's hours with
``v_s >= x_b`` and ``A_{s,b,d}`` the share of day ``d``'s hours.  The
MILP is::

    min  sum_{s,b} e_{s,b}
    s.t. e_{s,b} >= +- (L_{s,b} - sum_d (w_d / D) A_{s,b,d})
         sum_d u_d = N,   sum_d w_d = D,   w_d <= D u_d,   u_d binary

with ``D`` the days of the year.  **The peak day is always selected**
(``u = 1`` for the day holding the annual peak of the first series,
weight ``>= peak_weight``): VAD sizing is peak-driven.  That forcing is
our own criterion, not part of the cited method.

Output (``--output days.json``) is read by ``--typical-days``: each
day carries its measured 24 h profile per series, normalised to the
series' annual peak, which :func:`~opendss2gtopt.vad_time.expand_time`
applies to the loads of that class.

``python -m opendss2gtopt.vad_days series.csv -n 6 -o days.json``
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
from dataclasses import dataclass
from pathlib import Path

import numpy as np
from scipy.optimize import Bounds, LinearConstraint, milp
from scipy.sparse import lil_matrix
from gtopt_shared.check_options import parse_args_checked

from .vad_time import TypicalDay


@dataclass
class Selection:
    """The selected days: index (0-based day of year), weight, error."""

    days: list[int]
    weights: list[float]
    error: float
    peak_day: int


def read_series(path: str | Path) -> dict[str, np.ndarray]:
    """Hourly series from a CSV with a header row (one column each).

    A column named ``hour``/``time``/``datetime``/``date`` is skipped;
    the length is cut to whole days.
    """
    with open(path, encoding="utf-8", newline="") as fh:
        rows = list(csv.reader(fh))
    if len(rows) < 25:
        raise ValueError(f"{path}: needs a header and at least 24 hourly rows")
    head = [h.strip() for h in rows[0]]
    skip = {"hour", "time", "datetime", "date", "timestamp"}
    out: dict[str, np.ndarray] = {}
    for j, name in enumerate(head):
        if name.lower() in skip:
            continue
        vals = np.array([float(r[j]) for r in rows[1:] if len(r) > j and r[j].strip()])
        n = len(vals) // 24 * 24
        out[name] = vals[:n]
    if not out:
        raise ValueError(f"{path}: no data columns")
    lens = {len(v) for v in out.values()}
    if len(lens) != 1:
        raise ValueError(f"{path}: columns of different length")
    return out


def select_days(
    series: dict[str, np.ndarray],
    n_days: int,
    *,
    bins: int = 40,
    force_peak: bool = True,
    peak_weight: float = 1.0,
    mip_rel_gap: float = 1e-4,
) -> Selection:
    """The Poncelet duration-curve MILP (module doc) with HiGHS (scipy)."""
    names = list(series)
    hours = len(series[names[0]])
    n_all = hours // 24
    if n_days < 1 or n_days > n_all:
        raise ValueError(f"n_days must be in 1..{n_all}")
    first = series[names[0]].reshape(n_all, 24)
    peak_day = int(np.argmax(first.max(axis=1)))
    # rows of L and A: per series and level
    lvals: list[float] = []
    arows: list[np.ndarray] = []
    for name in names:
        v = series[name].reshape(n_all, 24)
        lo, hi = float(v.min()), float(v.max())
        levels = np.linspace(lo, hi, bins + 2)[1:-1] if hi > lo else np.array([lo])
        for x in levels:
            ge = v >= x
            lvals.append(float(ge.mean()))
            arows.append(ge.mean(axis=1))  # share of day d's hours
    nl = len(lvals)
    # columns: u (n_all), w (n_all), e (nl)
    nu, nw = n_all, n_all
    ncol = nu + nw + nl
    cost = np.zeros(ncol)
    cost[nu + nw :] = 1.0
    a = lil_matrix((2 * nl + 2 + n_all, ncol))
    lb: list[float] = []
    ub: list[float] = []
    r = 0
    for k in range(nl):
        # e_k + sum_d (A_kd/D) w_d >= L_k ;  e_k - sum_d (A_kd/D) w_d >= -L_k
        for sign in (1.0, -1.0):
            a[r, nu + nw + k] = 1.0
            for d in np.nonzero(arows[k])[0]:
                a[r, nu + d] = sign * arows[k][d] / n_all
            lb.append(sign * lvals[k])
            ub.append(np.inf)
            r += 1
    a[r, :nu] = 1.0
    lb.append(n_days)
    ub.append(n_days)
    r += 1
    a[r, nu : nu + nw] = 1.0
    lb.append(n_all)
    ub.append(n_all)
    r += 1
    for d in range(n_all):  # w_d - D u_d <= 0
        a[r, nu + d] = 1.0
        a[r, d] = -float(n_all)
        lb.append(-np.inf)
        ub.append(0.0)
        r += 1
    lo_b = np.zeros(ncol)
    hi_b = np.full(ncol, np.inf)
    hi_b[:nu] = 1.0
    if force_peak:
        lo_b[peak_day] = 1.0
        lo_b[nu + peak_day] = peak_weight
    integrality = np.zeros(ncol)
    integrality[:nu] = 1
    res = milp(
        cost,
        constraints=LinearConstraint(a.tocsr(), np.array(lb), np.array(ub)),
        bounds=Bounds(lo_b, hi_b),
        integrality=integrality,
        options={"mip_rel_gap": mip_rel_gap, "disp": False},
    )
    if res.x is None:
        raise RuntimeError(f"representative-day MILP failed: {res.message}")
    x = res.x
    chosen = [d for d in range(n_all) if x[d] > 0.5]
    return Selection(
        days=chosen,
        weights=[float(x[nu + d]) for d in chosen],
        error=float(res.fun),
        peak_day=peak_day,
    )


def to_days(series: dict[str, np.ndarray], sel: Selection) -> list[TypicalDay]:
    """The selection as :class:`TypicalDay` objects with measured profiles.

    The weights are rescaled to 365 days/yr (the typical-day mode's
    calendar) and the profiles normalised to each series' annual peak.
    """
    n_all = len(next(iter(series.values()))) // 24
    scale = 365.0 / n_all
    out = []
    for d, wt in zip(sel.days, sel.weights):
        profs = []
        for name, v in sorted(series.items()):
            peak = float(v.max()) or 1.0
            profs.append(
                (
                    name,
                    tuple(round(float(x) / peak, 6) for x in v[24 * d : 24 * d + 24]),
                )
            )
        first = next(iter(series.values()))
        load = float(first[24 * d : 24 * d + 24].max() / (first.max() or 1.0))
        out.append(
            TypicalDay(
                name="peak" if d == sel.peak_day else f"d{d + 1:03d}",
                weight=round(wt * scale, 9),
                load=round(load, 6),
                profiles=tuple(profs),
            )
        )
    # exact 365 after rounding
    gap = 365.0 - sum(t.weight for t in out)
    big = max(range(len(out)), key=lambda i: out[i].weight)
    t = out[big]
    out[big] = TypicalDay(t.name, t.weight + gap, t.load, t.flatten, t.pv, t.profiles)
    return out


def write_days(days: list[TypicalDay], path: Path, *, error: float) -> None:
    """Write the JSON read by ``--typical-days``."""
    data = {
        "method": "duration-curve MILP (Poncelet et al. 2017), peak day forced",
        "error": error,
        "days": [
            {
                "name": d.name,
                "weight": d.weight,
                "load": d.load,
                "profiles": {k: list(v) for k, v in d.profiles},
            }
            for d in days
        ],
    }
    path.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    """CLI: hourly series CSV -> representative days JSON."""
    p = argparse.ArgumentParser(
        prog="opendss2gtopt-vad-days",
        description="Representative days matching the duration curves "
        "(Poncelet et al. 2017), with the peak day forced.",
    )
    p.add_argument("series", type=Path, help="CSV, one hourly column per class")
    p.add_argument("-n", "--days", type=int, default=6, help="days to select")
    p.add_argument("-o", "--output", type=Path, required=True)
    p.add_argument("--bins", type=int, default=40, help="duration-curve levels")
    p.add_argument("--no-force-peak", action="store_true")
    args = parse_args_checked(p, argv)
    try:
        series = read_series(args.series)
        sel = select_days(
            series, args.days, bins=args.bins, force_peak=not args.no_force_peak
        )
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    days = to_days(series, sel)
    write_days(days, args.output, error=sel.error)
    for d in days:
        print(f"{d.name:<6} weight {d.weight:8.3f} d/yr  peak {d.load:.3f}")
    print(f"duration-curve error {sel.error:.4g}; wrote {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
