# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Overhead-line parameters from the tower geometry (modified Carson).

PowerFactory line types of class ``TypGeo`` (tower geometry) carry no
impedance: the solver computes it from the conductor positions and the
conductor types (``TypCon``).  This module does the same calculation
for the positive sequence of each circuit, following W. H. Kersting,
*Distribution System Modeling and Analysis*, ch. 4 (series impedance,
modified Carson equations) and ch. 5 (shunt admittance, potential
coefficients with image conductors):

* series, per unit length, ``ω = 2πf``, ``μ0 = 4π·1e-7`` H/m::

    z_ii = r_i + ωμ0/8 + j ωμ0/(2π) · ln(De / GMR_i)
    z_ij =       ωμ0/8 + j ωμ0/(2π) · ln(De / D_ij)
    De   = 658.5 · sqrt(ρ / f)  [m]   (ρ earth resistivity [Ω·m])

  (Kersting's 0.09530 + j0.12134 (ln(1/GMR) + 7.93402) Ω/mile at
  60 Hz, 100 Ω·m, in SI units);
* shunt: ``P_ii = ln(S_ii / RD_i) / (2πε0)``, ``P_ij = ln(S_ij /
  D_ij) / (2πε0)`` (S: distance to the image), ``C = P⁻¹``;
* earth wires are eliminated by Kron reduction (both matrices);
* bundles of ``n`` sub-conductors at spacing ``d`` (regular polygon of
  radius ``A = d / (2 sin(π/n))``): ``GMR_eq = (n·GMR·A^(n-1))^(1/n)``,
  the same for the radius, ``r_eq = r / n``;
* sag: the average height ``y − 2/3·sag`` (parabolic span);
* positive sequence of a circuit from its 3x3 phase matrices (circuits
  of a tower are taken one by one, mutual coupling between them
  ignored, as for TypTow couplings): ``z1 = Zs − Zm`` with ``Zs`` the
  mean of the diagonal and ``Zm`` the mean of the off-diagonal terms,
  exact for a transposed circuit and the symmetrical-component
  ``z11`` of an untransposed one; the same for ``y1``.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np

MU0 = 4.0e-7 * math.pi  # H/m
EPS0 = 8.8541878128e-12  # F/m


@dataclass(frozen=True)
class Conductor:
    """A phase or earth conductor (one sub-conductor, SI units).

    ``r`` [Ω/m], ``gmr`` and ``radius`` [m]; ``n_sub`` sub-conductors at
    spacing ``d_sub`` [m].
    """

    r: float
    gmr: float
    radius: float
    n_sub: int = 1
    d_sub: float = 0.0

    def bundle(self) -> tuple[float, float, float]:
        """Equivalent ``(r [Ω/m], GMR [m], radius [m])`` of the bundle."""
        n = max(self.n_sub, 1)
        if n == 1 or self.d_sub <= 0.0:
            return self.r, self.gmr, self.radius
        a = self.d_sub / (2.0 * math.sin(math.pi / n))
        return (
            self.r / n,
            (n * self.gmr * a ** (n - 1)) ** (1.0 / n),
            (n * self.radius * a ** (n - 1)) ** (1.0 / n),
        )


@dataclass(frozen=True)
class Wire:
    """A conductor at position ``x`` [m], average height ``y`` [m]."""

    x: float
    y: float
    conductor: Conductor


def _distance(a: Wire, b: Wire) -> float:
    return math.hypot(a.x - b.x, a.y - b.y)


def _image_distance(a: Wire, b: Wire) -> float:
    return math.hypot(a.x - b.x, a.y + b.y)


def _kron(m: np.ndarray, n_keep: int) -> np.ndarray:
    """Eliminate the rows / columns after ``n_keep`` (grounded wires)."""
    if m.shape[0] == n_keep:
        return m
    a = m[:n_keep, :n_keep]
    b = m[:n_keep, n_keep:]
    c = m[n_keep:, :n_keep]
    d = m[n_keep:, n_keep:]
    return a - b @ np.linalg.solve(d, c)


def series_matrix(
    phases: list[Wire], earth: list[Wire], freq: float, rho: float
) -> np.ndarray:
    """Phase series impedance [Ω/m], earth wires Kron-reduced."""
    wires = phases + earth
    n = len(wires)
    omega = 2.0 * math.pi * freq
    de = 658.5 * math.sqrt(rho / freq)
    re = omega * MU0 / 8.0
    k = omega * MU0 / (2.0 * math.pi)
    z = np.zeros((n, n), dtype=complex)
    for i, wi in enumerate(wires):
        r_i, gmr_i, _ = wi.conductor.bundle()
        for j, wj in enumerate(wires):
            if i == j:
                z[i, i] = r_i + re + 1j * k * math.log(de / gmr_i)
            else:
                z[i, j] = re + 1j * k * math.log(de / _distance(wi, wj))
    return _kron(z, len(phases))


def potential_matrix(phases: list[Wire], earth: list[Wire]) -> np.ndarray:
    """Phase potential coefficients [m/F], earth wires Kron-reduced."""
    wires = phases + earth
    n = len(wires)
    p = np.zeros((n, n))
    scale = 1.0 / (2.0 * math.pi * EPS0)
    for i, wi in enumerate(wires):
        _, _, rad_i = wi.conductor.bundle()
        for j, wj in enumerate(wires):
            d = rad_i if i == j else _distance(wi, wj)
            p[i, j] = scale * math.log(_image_distance(wi, wj) / d)
    return _kron(p, len(phases))


def sequence_value(m: np.ndarray) -> complex:
    """Positive-sequence value ``Zs − Zm`` of a 3x3 phase matrix."""
    n = m.shape[0]
    diag = complex(np.trace(m)) / n
    off = (complex(m.sum()) - complex(np.trace(m))) / (n * (n - 1))
    return diag - off


@dataclass(frozen=True)
class CircuitParams:
    """Positive sequence per km: ``z`` [Ω/km], ``b`` [µS/km]."""

    z: complex
    b: float


def circuit_params(
    phases: list[Wire], earth: list[Wire], freq: float, rho: float = 100.0
) -> CircuitParams:
    """Positive-sequence ``z`` [Ω/km] and ``b`` [µS/km] of one circuit."""
    z = series_matrix(phases, earth, freq, rho)
    c = np.linalg.inv(potential_matrix(phases, earth))
    z1 = sequence_value(z) * 1e3
    c1 = sequence_value(c.astype(complex)).real
    return CircuitParams(z=z1, b=2.0 * math.pi * freq * c1 * 1e3 * 1e6)
