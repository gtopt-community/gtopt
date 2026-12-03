# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Truth processes: what the power system actually does.

Each demand and each variable renewable is a :class:`TruthSeries`::

    truth(t) = max(0, forecast(t) * shock(t) + z(t) * (sigma_mw + sigma_rel * forecast(t)))

* ``forecast(t)`` -- the shape the engine also sees (:class:`Profile`);
* ``shock(t)``    -- truth-only multiplicative events (a cloud passage
  on a solar plant, a load pick-up) the forecast does not contain;
* ``z(t)``        -- a unit-variance AR(1) process on a 1-minute clock,
  ``z_{t+dt} = phi^(dt/60) z_t + sqrt(1 - phi^(2 dt/60)) eps``, the usual
  first-order model of short-term forecast errors (persistent, mean
  reverting); one seeded generator per series, so adding a series does
  not change the others.

Replayed series (:mod:`gtopt_opsim.replay`) replace ``truth(t)``.
"""

from __future__ import annotations

import math
from bisect import bisect_right

import numpy as np

from gtopt_opsim.config import ProfileSpec

#: Edge length of a shock's linear ramps [s].
SHOCK_EDGE_S = 60.0


def stream_rng(seed: int, name: str) -> np.random.Generator:
    """A generator keyed by ``(seed, name)`` -- stable across runs."""
    key = [int(seed) & 0xFFFFFFFF, *(ord(c) for c in name)]
    return np.random.default_rng(np.random.SeedSequence(key))


def interpolate(
    times: list[float], values: list[float], t: float, mode: str = "linear"
) -> float:
    """Value at ``t`` of a sampled series (held constant outside)."""
    if not times:
        raise ValueError("empty series")
    k = bisect_right(times, t) - 1
    if k < 0:
        return float(values[0])
    if k >= len(times) - 1 or mode == "hold":
        return float(values[k])
    t0, t1 = times[k], times[k + 1]
    w = (t - t0) / (t1 - t0)
    return float(values[k] + w * (values[k + 1] - values[k]))


class Profile:
    """Forecast shape of a profile spec, at scenario time ``t`` [s]."""

    def __init__(self, spec: ProfileSpec, start_s: float = 0.0) -> None:
        """Bind the spec to the time-of-day origin."""
        self.spec = spec
        self.start_s = start_s
        self._times = [float(p[0]) for p in spec.points]
        self._values = [float(p[1]) for p in spec.points]

    def hour_of_day(self, t: float) -> float:
        """Hour in [0, 24) of scenario time ``t``."""
        return ((self.start_s + t) / 3600.0) % 24.0

    def forecast(self, t: float) -> float:
        """Forecast value at ``t``."""
        s = self.spec
        if s.kind == "constant":
            return s.value
        if s.kind == "points":
            return interpolate(self._times, self._values, t, s.interpolation)
        h = self.hour_of_day(t)
        if s.kind == "solar":
            if not s.sunrise_h < h < s.sunset_h:
                return 0.0
            x = (h - s.sunrise_h) / (s.sunset_h - s.sunrise_h)
            return s.peak * math.sin(math.pi * x)
        # daily: cosine around the mean, maximum at peak_h
        return s.base + s.peak * math.cos(2.0 * math.pi * (h - s.peak_h) / 24.0)

    def shock(self, t: float) -> float:
        """Product of the active shock factors at ``t`` (1 = none)."""
        out = 1.0
        for t0, t1, factor in self.spec.shocks:
            if not t0 < t < t1:
                continue
            edge = min(SHOCK_EDGE_S, 0.5 * (t1 - t0))
            w = min(1.0, (t - t0) / edge, (t1 - t) / edge)
            out *= 1.0 + w * (factor - 1.0)
        return out


class TruthSeries:
    """Forecast x shock + AR(1) error, advanced in increasing time."""

    def __init__(self, name: str, profile: Profile, seed: int) -> None:
        """One series; the error stream is keyed by ``name``."""
        self.name = name
        self.profile = profile
        self.err = profile.spec.error_spec()
        self.rng = stream_rng(seed, "truth:" + name)
        self.z = 0.0
        self.t: float | None = None
        self.offset = 0.0  # additive steps (load_step events)

    def advance(self, t: float) -> float:
        """Truth at ``t`` (``t`` must not decrease between calls)."""
        if self.t is not None:
            dt = t - self.t
            if dt < 0.0:
                raise ValueError(f"{self.name}: time went backwards")
            if dt > 0.0:
                a = self.err.phi_per_min ** (dt / 60.0)
                self.z = a * self.z + math.sqrt(1.0 - a * a) * float(
                    self.rng.standard_normal()
                )
        self.t = t
        fc = self.profile.forecast(t)
        sigma = self.err.sigma_mw + self.err.sigma_rel * abs(fc)
        return max(0.0, fc * self.profile.shock(t) + self.z * sigma + self.offset)
