# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Empirical quantile mapping per calendar month × local hour of day.

ERA5 (0.25°) is the long record (1940-present); the Explorador Solar
(satellite irradiance and model temperature on a ~90 m–1 km grid,
2004-2016) is the local reference.  On the overlap hours the transfer

    x' = F_ref,(m,h)^-1 ( F_raw,(m,h)(x) )

is fitted for each calendar month ``m`` and local hour ``h`` (pooled
over ``h ± window``), on ``n_q`` quantiles, and applied to every ERA5
year.  It corrects the mean, the spread and the diurnal shape (the
coastal-fog morning, the Atacama clear-sky peak, the night-time cold
bias of a coarse cell) while keeping ERA5's day-to-day and year-to-year
sequence, hence its spatial and cross-variable correlation.

Kinds: ``additive`` (temperature; beyond the fitted range the end
offset is carried) and ``multiplicative`` (irradiance; beyond the range
the end ratio, zero stays zero, never negative).

The method and :data:`BC_VERSION` are recorded in the manifest; a
change of the algorithm bumps the version, so builds on different
versions are never taken as consistent.
"""

from __future__ import annotations

from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any

import numpy as np
import numpy.typing as npt

FloatArray = npt.NDArray[np.float64]
IntArray = npt.NDArray[np.int64]

BC_METHOD = "empirical quantile mapping per calendar month x local hour"
BC_VERSION = "qm-month-hour/1"
KINDS = ("additive", "multiplicative")
FIELD_KIND = {"temperature": "additive", "ghi": "multiplicative"}
"""Fields corrected by default and their kind."""
_EPS = 1e-9


class BiasError(ValueError):
    """A bias correction cannot be fitted or applied."""


@dataclass
class QMTable:
    """Fitted transfer: per (month, hour) the raw and reference quantiles."""

    field: str
    kind: str
    raw_q: FloatArray  # (12, 24, n_q)
    ref_q: FloatArray  # (12, 24, n_q)
    count: IntArray  # (12, 24) overlap samples per cell

    def summary(self) -> dict[str, Any]:
        """Mean shift (additive) or ratio (multiplicative) per month."""
        raw = self.raw_q.mean(axis=(1, 2))
        ref = self.ref_q.mean(axis=(1, 2))
        if self.kind == "additive":
            per_month = (ref - raw).round(3).tolist()
            key = "mean_shift_by_month"
        else:
            with np.errstate(divide="ignore", invalid="ignore"):
                per_month = np.where(raw > _EPS, ref / raw, 1.0).round(4).tolist()
            key = "mean_ratio_by_month"
        return {
            "field": self.field,
            "kind": self.kind,
            "quantiles": int(self.raw_q.shape[2]),
            "min_cell_samples": int(self.count.min()),
            key: per_month,
        }


def _cell_rows(
    month: IntArray, hour: IntArray, m: int, h: int, window: int
) -> npt.NDArray[np.bool_]:
    dh = np.abs(((hour - h) + 12) % 24 - 12)
    return (month == m) & (dh <= window)


def fit_qm(
    raw: FloatArray,
    ref: FloatArray,
    month: IntArray,
    hour: IntArray,
    *,
    field: str,
    kind: str | None = None,
    n_q: int = 51,
    window: int = 0,
    min_samples: int = 30,
) -> QMTable:
    """Fit on paired overlap hours (``raw``, ``ref``, local ``month``
    1-12 and ``hour`` 0-23 of each hour)."""
    k = kind or FIELD_KIND.get(field)
    if k not in KINDS:
        raise BiasError(f"bias correction of {field}: kind must be one of {KINDS}")
    raw = np.asarray(raw, dtype=float)
    ref = np.asarray(ref, dtype=float)
    if raw.shape != ref.shape or raw.shape != month.shape or raw.shape != hour.shape:
        raise BiasError("bias correction: raw, ref, month and hour differ in shape")
    ok = np.isfinite(raw) & np.isfinite(ref)
    if n_q < 3:
        raise BiasError("bias correction needs n_q >= 3")
    q = np.linspace(0.0, 1.0, n_q)
    raw_q = np.zeros((12, 24, n_q))
    ref_q = np.zeros((12, 24, n_q))
    count = np.zeros((12, 24), dtype=np.int64)
    for m in range(1, 13):
        for h in range(24):
            sel = ok & _cell_rows(month, hour, m, h, window)
            n = int(sel.sum())
            if n < min_samples:
                raise BiasError(
                    f"bias correction of {field}: month {m} hour {h} has {n} "
                    f"overlap hours (< {min_samples}); use more overlap years "
                    "or a larger window"
                )
            count[m - 1, h] = n
            raw_q[m - 1, h] = np.quantile(raw[sel], q)
            ref_q[m - 1, h] = np.quantile(ref[sel], q)
    return QMTable(field, k, raw_q, ref_q, count)


def _map_cell(x: FloatArray, rq: FloatArray, fq: FloatArray, kind: str) -> FloatArray:
    # strictly increasing abscissa (ties, e.g. the zeros of night hours,
    # take the first reference quantile of the tie)
    rq_u, idx = np.unique(rq, return_index=True)
    fq_u = np.maximum.accumulate(fq[idx])
    if rq_u.size == 1:
        if kind == "additive":
            return x + (fq_u[0] - rq_u[0])
        return x * (fq_u[0] / rq_u[0]) if rq_u[0] > _EPS else x.copy()
    y = np.interp(x, rq_u, fq_u)
    lo, hi = x < rq_u[0], x > rq_u[-1]
    if kind == "additive":
        y[lo] = x[lo] + (fq_u[0] - rq_u[0])
        y[hi] = x[hi] + (fq_u[-1] - rq_u[-1])
    else:
        top = fq_u[-1] / rq_u[-1] if rq_u[-1] > _EPS else 1.0
        y[hi] = x[hi] * top
        y = np.where(x <= _EPS, 0.0, np.maximum(y, 0.0))
    return y


def apply_qm(
    tab: QMTable, x: FloatArray, month: IntArray, hour: IntArray
) -> FloatArray:
    """Corrected series (same shape as ``x``)."""
    x = np.asarray(x, dtype=float)
    if x.shape != month.shape or x.shape != hour.shape:
        raise BiasError("apply bias correction: x, month and hour differ in shape")
    out = np.full_like(x, np.nan)
    finite = np.isfinite(x)
    for m in range(1, 13):
        for h in range(24):
            sel = finite & (month == m) & (hour == h)
            if sel.any():
                out[sel] = _map_cell(
                    x[sel], tab.raw_q[m - 1, h], tab.ref_q[m - 1, h], tab.kind
                )
    return out


def rescale_components(
    ghi_raw: FloatArray,
    ghi_bc: FloatArray,
    comps: Mapping[str, FloatArray],
    cap: float = 3.0,
) -> dict[str, FloatArray]:
    """DNI and DHI scaled by the GHI correction ratio (the source's diffuse
    fraction is kept; ratio capped at ``cap``, 1 where the raw GHI is 0)."""
    with np.errstate(divide="ignore", invalid="ignore"):
        ratio = np.where(ghi_raw > 1.0, ghi_bc / ghi_raw, 1.0)
    r: FloatArray = np.clip(np.nan_to_num(ratio, nan=1.0), 0.0, cap).astype(float)
    return {k: np.maximum(v * r, 0.0) for k, v in comps.items()}


def table_to_dict(tab: QMTable) -> dict[str, Any]:
    """Serialisable form (rounded quantiles) for the build directory."""
    return {
        "field": tab.field,
        "kind": tab.kind,
        "raw_q": np.round(tab.raw_q, 4).tolist(),
        "ref_q": np.round(tab.ref_q, 4).tolist(),
        "count": tab.count.tolist(),
    }


def table_from_dict(d: Mapping[str, Any]) -> QMTable:
    """Inverse of :func:`table_to_dict`."""
    return QMTable(
        str(d["field"]),
        str(d["kind"]),
        np.asarray(d["raw_q"], dtype=float),
        np.asarray(d["ref_q"], dtype=float),
        np.asarray(d["count"], dtype=np.int64),
    )
