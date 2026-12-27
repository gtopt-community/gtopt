# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""When a negative bus price counts as negative.

A price below zero falls in one of three classes; none is hidden:

* **noise**: within the dual tolerance of the solver.  The solver stops
  with reduced costs up to ``optimal_eps`` in the units of the scaled
  objective, so the price of one cell is known to
  ``optimal_eps × scale_objective / (duration × discount × probability)``
  USD/MWh, at most :data:`MAX_BAND`;
* **small**: below the noise, but above ``-SMALL_PRICE`` USD/MWh: a real
  price, too small to move a result;
* **negative**: the rest.  Only this class warns, and only its cells are
  attributed to a cause.

Noise and small prices are counted, with their minimum, in one INFO line
that names the band.  ``optimal_eps`` is the option of the run, else the
default of gtopt.  A run with a solver parameter file and no
``optimal_eps`` may use any tolerance: the band is then unknown, and
every price between ``-SMALL_PRICE`` and 0 is reported as small.
"""

from __future__ import annotations

import math
from collections.abc import Mapping
from typing import Any

import numpy as np
import pandas as pd

from ._reader import BlockWeights, map_ints
from ._resolve import model_options

#: Prices in ``(-SMALL_PRICE, 0)`` [USD/MWh] do not warn.
SMALL_PRICE = 0.01
#: Largest noise band [USD/MWh] (a cell of short duration, far discounted
#: and unlikely would else hide a real price).
MAX_BAND = 0.1
_HOURS_PER_YEAR = 8760.0


def _optimal_eps(options: Mapping[str, Any], scale: float) -> tuple[float | None, str]:
    """Dual tolerance of the run and where it comes from."""
    solver = dict(options.get("solver_options") or {})
    if options.get("method", "monolithic") == "monolithic":
        own = (options.get("monolithic_options") or {}).get("solver_options") or {}
        solver.update({k: v for k, v in own.items() if v is not None})
    eps = solver.get("optimal_eps")
    if eps:
        return float(eps), f"optimal_eps {float(eps):g}"
    if solver.get("param_file"):
        return None, "optimal_eps set by a solver parameter file, not known"
    eps = min(max(1e-6 / scale, 1e-9), 1e-1)
    return eps, f"optimal_eps {eps:g}, the default"


def _discounts(planning: Mapping[str, Any]) -> dict[int, float]:
    """Discount factor per stage, as the LP costs use it."""
    sim = planning.get("simulation", {}) or {}
    rate = sim.get("annual_discount_rate")
    if rate is None:
        rate = (planning.get("options", {}) or {}).get("annual_discount_rate")
    rate = float(rate or 0.0)
    hours = [float(b.get("duration", 1.0)) for b in sim.get("block_array", []) or []]
    out: dict[int, float] = {}
    for i, stage in enumerate(sim.get("stage_array", []) or []):
        start = sum(hours[: int(stage.get("first_block") or 0)])
        own = stage.get("discount_factor")
        out[int(stage.get("uid", i + 1))] = (1.0 if own is None else float(own)) * (
            1.0 + rate
        ) ** (-start / _HOURS_PER_YEAR)
    return out


class PriceTol:
    """The classes of the module doc for one run.  *fixed* [USD/MWh]
    replaces them by one limit: a price below ``-fixed`` is negative, and
    the others are not classed."""

    def __init__(self, planning: Mapping[str, Any], fixed: float | None = None) -> None:
        self.fixed = fixed
        mopts = model_options(planning)
        scale = float(mopts.get("scale_objective") or 1000.0)
        eps, source = _optimal_eps(planning.get("options", {}) or {}, scale)
        #: ``optimal_eps × scale_objective``; ``None`` = not known.
        self.unit = None if eps is None else eps * scale
        self.weights = BlockWeights(dict(planning))
        self.discount = _discounts(planning)
        if self.unit is None:
            self.source = f"noise band not known: {source}"
        else:
            self.source = f"noise band from {source}, scale_objective {scale:g}"

    def band(self, rows: Any) -> np.ndarray:
        """Noise band [USD/MWh] of each row of *rows* (record batch or
        frame with the time columns); 0 when it is not known."""
        frame = isinstance(rows, pd.DataFrame)
        names = rows.columns if frame else rows.schema.names
        count = len(rows) if frame else rows.num_rows
        if self.unit is None:
            return np.zeros(count)
        weight = np.ones(count)
        for name, table, other in (
            ("block", self.weights, 1.0),
            ("stage", self.discount, 1.0),
            ("scenario", self.weights.prob, 0.0),
        ):
            if table and name in names:
                weight = weight * map_ints(rows[name], table, other)
        with np.errstate(divide="ignore"):
            return np.minimum(self.unit / weight, MAX_BAND)

    def limit(self, rows: Any) -> np.ndarray:
        """A price of a row counts as negative below ``-limit``."""
        if self.fixed is not None:
            count = len(rows) if isinstance(rows, pd.DataFrame) else rows.num_rows
            return np.full(count, self.fixed)
        return np.maximum(self.band(rows), SMALL_PRICE)

    def any_negative(self, prices: pd.DataFrame) -> bool:
        """True when a row of *prices* counts as negative."""
        return bool((prices["value"].to_numpy() < -self.limit(prices)).any())

    def clean(self, prices: pd.DataFrame) -> pd.DataFrame:
        """*prices* with the noise and small negatives set to 0."""
        value = prices["value"].to_numpy()
        keep = (value >= 0.0) | (value < -self.limit(prices))
        return prices.assign(value=np.where(keep, value, 0.0))

    @property
    def text(self) -> str:
        """The limit, for a message."""
        if self.fixed is not None:
            return f"-{self.fixed:g} $/MWh"
        return f"-{SMALL_PRICE:g} $/MWh and the noise band"


class SmallPrices:
    """Count, hours and minimum of the noise and small negative prices."""

    def __init__(self, tol: PriceTol) -> None:
        self.tol = tol
        self.stats = {
            name: {"cells": 0, "hours": 0.0, "min": 0.0} for name in ("noise", "small")
        }
        self.band = [math.inf, 0.0]

    def add(self, values: np.ndarray, rows: Any, hours: np.ndarray) -> None:
        """Fold *values* (one per row of *rows*)."""
        if self.tol.fixed is not None:
            return
        low = np.flatnonzero(values < 0.0)
        if low.size == 0:
            return
        if isinstance(rows, pd.DataFrame):
            rows = rows.iloc[low]
        else:
            rows = rows.take(low)
        value, hours = values[low], hours[low]
        band, limit = self.tol.band(rows), self.tol.limit(rows)
        self.band = [
            min(self.band[0], float(band.min())),
            max(self.band[1], float(band.max())),
        ]
        noise = value >= -band
        for name, mask in (("noise", noise), ("small", ~noise & (value >= -limit))):
            if mask.any():
                acc = self.stats[name]
                acc["cells"] += int(mask.sum())
                acc["hours"] += float(hours[mask].sum())
                acc["min"] = min(acc["min"], float(value[mask].min()))

    def summary(self) -> dict | None:
        """JSON-ready totals (``None`` when there is no such price)."""
        if not any(s["cells"] for s in self.stats.values()):
            return None
        return {
            **self.stats,
            "band_min": self.band[0],
            "band_max": self.band[1],
            "source": self.tol.source,
        }


def small_prices_line(small: dict, aggregate_only: bool = False) -> str:
    """The INFO line of :meth:`SmallPrices.summary`."""

    def _one(name: str) -> str:
        acc = small[name]
        text = f"{acc['cells']} bus-block(s)"
        if acc["cells"] and not aggregate_only:
            text += f" (min {acc['min']:.3g} $/MWh)"
        return text

    low, high = small["band_min"], small["band_max"]
    band = f"{low:.2g}" if low == high else f"{low:.2g} to {high:.2g}"
    source = small["source"] + (f": {band} $/MWh" if high > 0.0 else "")
    return (
        f"not counted as negative: solver noise {_one('noise')}; small real "
        f"prices above -{SMALL_PRICE:g} $/MWh {_one('small')} [{source}]"
    )
