# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Span and line wildfire risk per day.

``R[s, d] = w(class_s) * g(danger[s, d]) * length_s [km]``

* ``w`` -- weight of the span's structural class (CONAF 2024 map),
* ``g`` -- weather multiplier of the day's danger (EFFIS FWI class or
  DMC 30-30-30 count),
* ``length_s`` -- span length in km (risk is per unit of exposed line).

Line risk ``R[l, d]`` aggregates its spans by ``sum`` (default: total
exposed risk, grows with length), ``max`` (the worst span) or ``mean``,
the three per-line risk metrics compared by Piansky et al. (2024),
arXiv:2409.20511.
"""

from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from datetime import date
from typing import Any

from gtopt_wildfire._danger import DangerCell
from gtopt_wildfire._route import SpanGeom
from gtopt_wildfire._structural import SpanClass

LINE_AGG = ("sum", "max", "mean")


@dataclass(frozen=True)
class SpanRisk:
    """Risk of one span on each day (``nan`` where no danger data)."""

    geom: SpanGeom
    cls: SpanClass
    danger: list[DangerCell | None]
    risk: list[float]


def span_risks(
    spans: Sequence[SpanGeom],
    classes: Mapping[tuple[str, int], SpanClass],
    danger: Mapping[tuple[str, int], list[DangerCell | None]],
) -> list[SpanRisk]:
    """``w * g * length_km`` per span and day."""
    out: list[SpanRisk] = []
    for s in spans:
        key = (s.line, s.span)
        c = classes[key]
        cells = danger[key]
        risk = [
            math.nan if cell is None else c.weight * cell.g * s.length_m / 1000.0
            for cell in cells
        ]
        out.append(SpanRisk(s, c, cells, risk))
    return out


def line_risk(
    risks: Sequence[SpanRisk], n_days: int, how: str = "sum"
) -> dict[str, list[float]]:
    """Per line and day: aggregate of its span risks (``nan`` spans skipped;
    a day with no span data is ``nan``)."""
    if how not in LINE_AGG:
        raise ValueError(f"line aggregation must be one of {LINE_AGG}")
    by_line: dict[str, list[SpanRisk]] = {}
    for r in risks:
        by_line.setdefault(r.geom.line, []).append(r)
    out: dict[str, list[float]] = {}
    for line, rs in by_line.items():
        row = []
        for d in range(n_days):
            vals = [r.risk[d] for r in rs if not math.isnan(r.risk[d])]
            if not vals:
                row.append(math.nan)
            elif how == "sum":
                row.append(sum(vals))
            elif how == "max":
                row.append(max(vals))
            else:
                row.append(sum(vals) / len(vals))
        out[line] = row
    return out


def _clean(x: float) -> float | None:
    return None if math.isnan(x) else round(x, 6)


def geojson(
    risks: Sequence[SpanRisk],
    days: Sequence[date],
    map_day: int = 0,
    meta: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """FeatureCollection of span LineStrings for the GUI map.

    ``danger`` / ``risk`` are the values of day ``map_day``; the full
    series are in ``danger_by_date`` / ``risk_by_date``."""
    feats = []
    for r in risks:
        cell = r.danger[map_day] if r.danger else None
        feats.append(
            {
                "type": "Feature",
                "geometry": {
                    "type": "LineString",
                    "coordinates": [
                        [round(r.geom.lon_a, 6), round(r.geom.lat_a, 6)],
                        [round(r.geom.lon_b, 6), round(r.geom.lat_b, 6)],
                    ],
                },
                "properties": {
                    "line": r.geom.line,
                    "span": r.geom.span,
                    "length_m": round(r.geom.length_m, 1),
                    "class": r.cls.cls,
                    "class_weight": r.cls.weight,
                    "danger": None if cell is None else cell.level,
                    "danger_value": None if cell is None else round(cell.value, 3),
                    "danger_source": None if cell is None else cell.source,
                    "risk": _clean(r.risk[map_day]) if r.risk else None,
                    "danger_by_date": {
                        d.isoformat(): (None if c is None else c.level)
                        for d, c in zip(days, r.danger)
                    },
                    "risk_by_date": {
                        d.isoformat(): _clean(v) for d, v in zip(days, r.risk)
                    },
                },
            }
        )
    out: dict[str, Any] = {"type": "FeatureCollection", "features": feats}
    out["metadata"] = {
        "map_date": days[map_day].isoformat() if days else None,
        **(meta or {}),
    }
    return out
