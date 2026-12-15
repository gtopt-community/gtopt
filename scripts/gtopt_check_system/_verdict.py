# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Disagreements between sources and their verdict.

A difference between the case and Infotécnica is a disagreement to be
resolved, not a case error by default.  Each compared quantity carries
the values of every reference source that has one (``infotecnica``,
``peer`` = another gtopt case of the same system, e.g. the PLEXOS case
when auditing the PLP one, ``cne``, ...; a source equal to the case
within :data:`COPY_TOL` is a copy of the same model and is not counted)
plus the built-in physical
plausibility of the case and of the Infotécnica value.  The verdict:

``case_wrong``
    the case disagrees with Infotécnica and with at least one more
    independent source, or only the case value fails plausibility;
``infotecnica_suspect``
    Infotécnica disagrees with the case and another source, or only
    the Infotécnica value fails plausibility (candidates to report to
    the CEN, never corrections);
``unresolved``
    no second source and no plausibility decision.

Confidence of a ``case_wrong`` row: ``high`` with >= 2 independent
sources against the case (Infotécnica + one more), ``medium`` with
Infotécnica + plausibility only.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

CASE_WRONG = "case_wrong"
INFOTEC_SUSPECT = "infotecnica_suspect"
UNRESOLVED = "unresolved"
REFERENCE = "infotecnica"
#: A source within this relative distance of the case is a copy of the
#: same model (e.g. the PLP and PLEXOS reductions of the CEN share their
#: equivalents), not an independent confirmation.
COPY_TOL = 0.005


def rel_err(value: float | None, ref: float | None) -> float | None:
    """``value / ref - 1`` (``None`` when not comparable)."""
    if value is None or ref is None or ref == 0:
        return None
    if not (math.isfinite(value) and math.isfinite(ref)):
        return None
    return value / ref - 1.0


def agrees(value: float | None, ref: float | None, tol: float) -> bool | None:
    """Within ``tol`` in log terms (symmetric: x2 and x0.5 are alike)."""
    if value is None or ref is None or value <= 0 or ref <= 0:
        if value is not None and ref is not None and value == ref:
            return True
        return None
    return abs(math.log(value / ref)) <= math.log1p(tol)


@dataclass
class Opinion:
    """Values of one quantity by source, and the plausibility checks."""

    case: float | None
    sources: dict[str, float | None] = field(default_factory=dict)
    case_plausible: bool | None = None
    infotec_plausible: bool | None = None

    def verdict(self, tol: float) -> tuple[str, str, list[str]]:
        """(verdict, confidence, sources against the case)."""
        ref = self.sources.get(REFERENCE)
        against = [REFERENCE]
        backing = []
        for name, val in self.sources.items():
            if name == REFERENCE or val is None:
                continue
            a_case = agrees(self.case, val, tol)
            a_ref = agrees(ref, val, tol)
            if a_case and agrees(self.case, val, COPY_TOL):
                continue  # same model, not an independent source
            if a_ref and not a_case:
                against.append(name)
            elif a_case and not a_ref:
                backing.append(name)
        if len(against) >= 2 and not backing:
            return CASE_WRONG, "high", against
        if backing and len(against) == 1:
            return INFOTEC_SUSPECT, "", backing
        if self.case_plausible is False and self.infotec_plausible is not False:
            return CASE_WRONG, "medium", against + ["plausibility"]
        if self.infotec_plausible is False and self.case_plausible is not False:
            return INFOTEC_SUSPECT, "", ["plausibility"]
        return UNRESOLVED, "", against + backing


# --- physical plausibility --------------------------------------------------

#: Overhead-line positive-sequence reactance per km [Ω/km] (all classes);
#: cables sit lower (0.08 - 0.2), so the lower end is cable-tolerant.
X_PER_KM = (0.08, 0.6)
#: X/R of lines by voltage class [kV] -> (min, max).
XR_LINE = ((300.0, 8.0, 40.0), (180.0, 3.0, 20.0), (90.0, 1.5, 12.0), (0.0, 0.5, 8.0))
#: Short-circuit impedance of power transformers on their rating [p.u.].
Z_TRAFO = (0.03, 0.30)


def xr_range(kv: float | None) -> tuple[float, float] | None:
    if not kv:
        return None
    for lo_kv, lo, hi in XR_LINE:
        if kv >= lo_kv:
            return lo, hi
    return None


def line_plausible(
    r_pu: float | None, x_pu: float | None, kv: float | None, length_km: float | None
) -> bool | None:
    """R/X of an overhead corridor of ``length_km`` at ``kv``."""
    if x_pu is None or x_pu <= 0 or not kv:
        return None
    ok = True
    if length_km and length_km > 1.0:
        x_ohm_km = x_pu * kv * kv / 100.0 / length_km
        ok = X_PER_KM[0] <= x_ohm_km <= X_PER_KM[1]
    rng = xr_range(kv)
    if r_pu and r_pu > 0 and rng:
        ok = ok and rng[0] <= x_pu / r_pu <= rng[1]
    return ok


def trafo_plausible(x_pu: float | None, s_mva: float | None) -> bool | None:
    """Short-circuit reactance of a transformer group of ``s_mva``."""
    if x_pu is None or x_pu <= 0 or not s_mva:
        return None
    z = x_pu * s_mva / 100.0
    return Z_TRAFO[0] <= z <= Z_TRAFO[1]


def hydro_plausible(pf: float | None) -> bool | None:
    """P = rho g Q H eta: PF [MW/(m3/s)] = 9.81e-3 H eta; heads 2-1300 m
    at eta 0.80-0.95 give PF in [0.016, 12.1]."""
    if pf is None:
        return None
    return 9.81e-3 * 2 * 0.80 <= pf <= 9.81e-3 * 1300 * 0.95


def battery_plausible(
    p_mw: float | None, e_mwh: float | None, eff: float | None = None
) -> bool | None:
    """E/P in [0.25, 12] h and a one-way efficiency in [0.75, 1]."""
    if not p_mw or not e_mwh:
        return None
    ok = 0.25 <= e_mwh / p_mw <= 12.0
    if eff is not None:
        ok = ok and 0.75 <= eff <= 1.0
    return ok
