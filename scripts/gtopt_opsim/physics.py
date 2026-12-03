# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit response and aggregated single-area frequency dynamics.

The model is the classic load-frequency-control loop (Kundur, *Power
System Stability and Control*, ch. 11; Bevrani, *Robust Power System
Frequency Control*):

* **swing** of one equivalent machine (centre-of-inertia frequency)::

      2 H S / f0 * d(df)/dt = P_gen - P_load * (1 + D * df / f0)

  ``H`` [s] on ``S`` [MVA], load damping ``D`` [% load per % frequency];
* **primary control**: per unit a droop governor with dead band and a
  first-order turbine/governor lag ``T_g``::

      T_g * dg/dt = -(pmax / (R f0)) * db(df) - g,   g within the headroom

* **set-point following** (secondary/tertiary): the commanded set
  point reaches the unit after a transport delay ``delay_s``, passes a
  first-order lag ``lag_s`` and is ramp-limited [MW/min]; AGC moves are
  part of the command;
* **variable renewables**: output = min(available, curtailment cap), no
  governor (frequency-insensitive inverter mode).

Frequency and governors integrate on ``substep_s`` (semi-implicit
Euler: frequency first, governors on the new frequency); set points move
once per simulation step.  State is vectorised over units (NumPy).
"""

from __future__ import annotations

import math
from bisect import bisect_right
from collections import deque
from dataclasses import dataclass

import numpy as np

from gtopt_opsim.config import SystemSpec, UnitSpec


@dataclass(slots=True)
class StepReport:
    """What happened to the units during one step."""

    ramp_limited: np.ndarray  # bool per unit
    shortfall: np.ndarray  # MW the ramp limit left between command and output


class Plant:
    """All units of the system, vectorised."""

    def __init__(self, units: list[UnitSpec], f0: float) -> None:
        """Build the state arrays from the specs."""
        self.units = units
        self.names = [u.name for u in units]
        self.index = {n: i for i, n in enumerate(self.names)}
        n = len(units)
        self.f0 = f0
        self.renewable = np.array([u.renewable for u in units], dtype=bool)
        self.pmin = np.array([u.pmin for u in units], dtype=float)
        self.pmax = np.array([u.pmax for u in units], dtype=float)
        self.ramp_up = np.array([u.ramp_up / 60.0 for u in units])  # MW/s
        self.ramp_down = np.array([u.ramp_down / 60.0 for u in units])
        self.delay = np.array([u.delay_s for u in units])
        self.lag = np.array([u.lag_s for u in units])
        self.deadband = np.array([u.deadband_hz for u in units])
        self.tgov = np.array([u.governor_s for u in units])
        gain = [
            0.0 if (u.renewable or u.droop is None) else u.pmax / (u.droop * f0)
            for u in units
        ]
        self.gov_gain = np.array(gain)  # MW/Hz
        self.cost = np.array([u.cost for u in units], dtype=float)
        self.online = np.array([u.online for u in units], dtype=bool)
        self.p_sched = np.zeros(n)  # set-point part of the output
        self.gov = np.zeros(n)  # governor part
        self.avail = np.zeros(n)  # renewables: available power
        self.cap = self.pmax.copy()  # renewables: curtailment cap
        self._history: deque[tuple[float, np.ndarray]] = deque()
        self._max_delay = float(self.delay.max()) if n else 0.0

    # ── state ────────────────────────────────────────────────────────

    def initialise(self, p0: np.ndarray) -> None:
        """Set the outputs (and the command history) to ``p0``."""
        self.p_sched = np.where(self.online, np.clip(p0, self.pmin, self.pmax), 0.0)
        self.p_sched[self.renewable] = 0.0
        self.cap = np.where(self.renewable, self.pmax, self.cap)
        self.gov[:] = 0.0
        self._history.clear()

    def output(self) -> np.ndarray:
        """Actual output of every unit [MW]."""
        conv = np.where(self.online, self.p_sched + self.gov, 0.0)
        ren = np.where(self.online, np.minimum(self.avail, self.cap), 0.0)
        return np.where(self.renewable, ren, conv)

    def headroom(self) -> tuple[np.ndarray, np.ndarray]:
        """Room to move up / down from the present output [MW]."""
        p = self.output()
        up = np.where(self.online & ~self.renewable, self.pmax - p, 0.0)
        dn = np.where(self.online & ~self.renewable, p - self.pmin, 0.0)
        return np.maximum(up, 0.0), np.maximum(dn, 0.0)

    def cost_rate(self) -> float:
        """Production cost rate [$/h] of the present outputs."""
        p = self.output()
        a, b, c = self.cost[:, 0], self.cost[:, 1], self.cost[:, 2]
        on = self.online.astype(float)
        return float(np.sum(on * a + b * p + c * p * p))

    def trip(self, name: str) -> None:
        """Forced outage: output to zero at once."""
        i = self.index[name]
        self.online[i] = False
        self.p_sched[i] = 0.0
        self.gov[i] = 0.0

    def restore(self, name: str) -> None:
        """Back online at pmin (renewables: at availability)."""
        i = self.index[name]
        self.online[i] = True
        self.p_sched[i] = 0.0 if self.renewable[i] else self.pmin[i]

    def derate(self, name: str, pmax: float) -> None:
        """New maximum output (the output follows at once if above)."""
        i = self.index[name]
        self.pmax[i] = max(pmax, self.pmin[i])
        self.p_sched[i] = min(self.p_sched[i], self.pmax[i])

    # ── dynamics ─────────────────────────────────────────────────────

    def _delayed(self, t: float, cmd: np.ndarray) -> np.ndarray:
        """Command seen by each unit after its transport delay."""
        self._history.append((t, cmd.copy()))
        while len(self._history) > 1 and self._history[1][0] <= t - self._max_delay:
            self._history.popleft()
        if self._max_delay <= 0.0:
            return cmd
        times = [h[0] for h in self._history]
        out = cmd.copy()
        for i in np.nonzero(self.delay > 0.0)[0]:
            k = bisect_right(times, t - self.delay[i]) - 1
            # Before the first recorded command the unit holds its output.
            out[i] = self._history[k][1][i] if k >= 0 else self.p_sched[i]
        return np.asarray(out, dtype=float)

    def move_setpoints(self, t: float, dt: float, cmd: np.ndarray) -> StepReport:
        """Follow the commanded set points over one step of ``dt`` s."""
        seen = self._delayed(t, cmd)
        target = np.clip(seen, self.pmin, self.pmax)
        with np.errstate(divide="ignore", invalid="ignore"):
            frac = np.where(self.lag > 0.0, 1.0 - np.exp(-dt / self.lag), 1.0)
        want = (target - self.p_sched) * frac
        step = np.clip(want, -self.ramp_down * dt, self.ramp_up * dt)
        limited = np.abs(want - step) > 1e-9
        conv = self.online & ~self.renewable
        self.p_sched = np.where(conv, self.p_sched + step, self.p_sched)
        # Renewable command = curtailment cap.
        self.cap = np.where(self.renewable, np.maximum(seen, 0.0), self.cap)
        limited &= conv
        shortfall = np.where(limited, np.abs(target - self.p_sched), 0.0)
        return StepReport(ramp_limited=limited, shortfall=shortfall)

    def governors(self, df: float, dt: float) -> None:
        """Advance the droop governors by ``dt`` s at frequency deviation ``df``."""
        dev = math.copysign(1.0, df) * np.maximum(abs(df) - self.deadband, 0.0)
        target = -self.gov_gain * dev
        up, dn = self.pmax - self.p_sched, self.p_sched - self.pmin
        target = np.clip(target, -np.maximum(dn, 0.0), np.maximum(up, 0.0))
        self.gov += (target - self.gov) * (1.0 - np.exp(-dt / self.tgov))
        self.gov = np.clip(self.gov, -np.maximum(dn, 0.0), np.maximum(up, 0.0))
        self.gov = np.where(self.online & ~self.renewable, self.gov, 0.0)


class Frequency:
    """Centre-of-inertia frequency deviation of one area."""

    def __init__(self, spec: SystemSpec, base_mva: float) -> None:
        """Area constants."""
        if base_mva <= 0.0:
            raise ValueError("system base must be > 0 MVA")
        self.spec = spec
        self.f0 = spec.f0_hz
        self.m = 2.0 * spec.inertia_s * base_mva / spec.f0_hz  # MW s / Hz
        self.df = 0.0

    @property
    def hz(self) -> float:
        """Absolute frequency [Hz]."""
        return self.f0 + self.df

    def load_with_damping(self, load: float) -> float:
        """Load including its frequency sensitivity [MW]."""
        return load * (1.0 + self.spec.load_damping * self.df / self.f0)

    def advance(self, p_gen: float, load: float, dt: float) -> float:
        """Integrate the swing equation over ``dt`` s; return the imbalance."""
        imbalance = p_gen - self.load_with_damping(load)
        self.df += imbalance / self.m * dt
        return imbalance


def frequency_response(plant: Plant, spec: SystemSpec, load: float) -> float:
    """Natural frequency response beta [MW/Hz] (> 0): governors + load."""
    gov = float(np.sum(plant.gov_gain[plant.online]))
    return gov + spec.load_damping * load / spec.f0_hz
