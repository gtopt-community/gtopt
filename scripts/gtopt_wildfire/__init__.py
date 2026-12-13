# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_wildfire -- per-span, date- and weather-dependent wildfire risk of
transmission lines, turned into gtopt's PSPS input
(``LineCommitment.status_cost``).

``R[s, d] = w(structural class of span s) * g(fire-weather danger of
span s on day d) * length_s [km]``; line risk aggregates its spans and
``status_cost[l, b] = K * R[l, d(b)]``.

Use as a module or through the ``gtopt-wildfire`` script::

    python -m gtopt_wildfire --help

See ``docs/methods/wildfire-span-risk.md``.
"""

from gtopt_wildfire._fwi import FwiDay, NoonWeather, effis_class, fwi_series
from gtopt_wildfire._risk import SpanRisk, line_risk, span_risks
from gtopt_wildfire._route import SpanGeom, spans_from_planning, spans_from_towers

__all__ = [
    "FwiDay",
    "NoonWeather",
    "SpanGeom",
    "SpanRisk",
    "effis_class",
    "fwi_series",
    "line_risk",
    "span_risks",
    "spans_from_planning",
    "spans_from_towers",
]
