# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""SCADA emulation: latency, noise, stale values.

The truth is recorded every step under flat keys (``demand:d2``,
``gen_avail:solar``, ``gen_mw:coal``, ``status:coal``, ``line:l1_3``,
``freq``).  A measurement at ``t`` returns the record of
``t - latency_s`` (the newest not younger than that) with

* Gaussian noise on MW values (``noise_mw + noise_rel * |value|``) and
  on the frequency (``noise_hz``); statuses are exact;
* drop-outs: with probability ``dropout`` a value keeps its last
  delivered reading (a stale RTU / ICCP point);
* freezes (``scada_freeze`` event): every value stale.

The random stream is keyed by the scenario seed, and the number of draws
per call does not depend on the values, so runs are reproducible.
"""

from __future__ import annotations

import math
from collections import deque

from gtopt_opsim.config import ScadaOptions
from gtopt_opsim.processes import stream_rng

#: Key prefixes that carry exact (noise-free) values.
EXACT_PREFIXES = ("status:", "line:")


class Scada:
    """The measurement chain between the truth and the control centre."""

    def __init__(self, opts: ScadaOptions, seed: int) -> None:
        """Empty history."""
        self.opts = opts
        self.rng = stream_rng(seed, "scada")
        self.history: deque[tuple[float, dict[str, float]]] = deque()
        self.last: dict[str, float] = {}
        self.frozen_until = -math.inf

    def record(self, t: float, values: dict[str, float]) -> None:
        """Store the truth of time ``t`` (times must increase)."""
        self.history.append((t, dict(values)))
        horizon = t - self.opts.latency_s
        while len(self.history) > 1 and self.history[1][0] <= horizon:
            self.history.popleft()

    def freeze(self, until: float) -> None:
        """Hold every value until ``until``."""
        self.frozen_until = max(self.frozen_until, until)

    def _aged(self, t: float) -> dict[str, float]:
        if not self.history:
            raise RuntimeError("SCADA has no recorded values")
        target = t - self.opts.latency_s
        chosen = self.history[0][1]
        for ht, vals in self.history:
            if ht <= target + 1e-9:
                chosen = vals
            else:
                break
        return chosen

    def measure(self, t: float) -> dict[str, float]:
        """Measured values at ``t``."""
        truth = self._aged(t)
        frozen = t < self.frozen_until
        out: dict[str, float] = {}
        for key in sorted(truth):
            value = truth[key]
            u_drop = float(self.rng.random())
            z = float(self.rng.standard_normal())
            if key in self.last and (frozen or u_drop < self.opts.dropout):
                out[key] = self.last[key]
                continue
            if key.startswith(EXACT_PREFIXES):
                out[key] = value
            elif key == "freq":
                out[key] = value + z * self.opts.noise_hz
            else:
                sigma = self.opts.noise_mw + self.opts.noise_rel * abs(value)
                out[key] = value + z * sigma
        self.last.update(out)
        return out
