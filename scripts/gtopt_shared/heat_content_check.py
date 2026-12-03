# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Plausibility check of ``Fuel.heat_content`` against ``Generator.heat_rate``.

The fuel-derived emission rate of a unit is
``heat_rate [fu/MWh] × heat_content [GJ/fu] × factor [t/GJ]``, so a
``heat_content`` given in another fuel unit than the source's heat rate
(GJ per tonne against a heat rate in dam3/MWh) scales every
unit on that fuel by the same wrong factor and nothing in the LP notices.
The implied LHV efficiency ``η = 3.6 / (heat_rate × heat_content)`` does:

* ``eta_high`` — η above :data:`ETA_MAX` (beyond the best combined
  cycle);
* ``eta_low`` — η below :data:`ETA_MIN`;
* ``dual_fuel`` — one machine on two fuel families (CEN names it
  ``<PLANT>-<CONFIG>_<FUEL>[_<TRANCHE>]``: ``NEHUENCO_1-TG+TV_DIE`` and
  ``NEHUENCO_1-TG+TV_GNL_A``) whose median η differ by more than
  :data:`DUAL_FUEL_RATIO`.  The same turbines burn both fuels at nearly
  the same efficiency, so a large gap points at one fuel's unit.

The check is O(generators), runs on every emission-defaults pass and
only reports (log + emissions report); it changes nothing.
"""

from __future__ import annotations

import logging
import statistics
from dataclasses import dataclass
from typing import Any

logger = logging.getLogger(__name__)

#: Highest plausible LHV efficiency of a fuel-fired unit.
ETA_MAX = 0.65
#: Lowest plausible LHV efficiency of a fuel-fired unit.
ETA_MIN = 0.10
#: Largest plausible ratio of the efficiencies of one machine on two fuels.
DUAL_FUEL_RATIO = 1.15

_MWH_GJ = 3.6

#: Fuel tokens of CEN unit names -> fuel family of the dual-fuel check.
_FUEL_TOKEN_FAMILY: dict[str, str] = {
    "GN": "gas",
    "GNL": "gas",
    "DIE": "liquid",
    "DIESEL": "liquid",
    "FO": "liquid",
    "FO6": "liquid",
    "IFO": "liquid",
    "HFO": "liquid",
    "GLP": "lpg",
    "CARBON": "coal",
    "PETCOKE": "coal",
}

#: Findings listed in the log line (all of them go to the report).
_LOG_SAMPLE = 5


@dataclass(frozen=True, slots=True)
class HeatContentFinding:
    """One implausible implied efficiency."""

    kind: str  # "eta_high" | "eta_low" | "dual_fuel"
    generator: str
    fuel: str
    efficiency: float
    detail: str = ""

    def to_dict(self) -> dict[str, Any]:
        """JSON view for the emissions report."""
        return {
            "kind": self.kind,
            "generator": self.generator,
            "fuel": self.fuel,
            "efficiency": round(self.efficiency, 4),
            "detail": self.detail,
        }


def _tokens(name: str) -> list[str]:
    out = name.strip().upper()
    for sep in (" ", "-"):
        out = out.replace(sep, "_")
    return [t for t in out.split("_") if t]


def _machine_key(name: str) -> tuple[str, str] | None:
    """``(machine, fuel family)`` of a CEN unit name, or ``None``.

    The machine is the name up to its last fuel token
    (``NEHUENCO_1-TG+TV_GNL_A`` -> ``NEHUENCO_1_TG+TV``, ``gas``).
    """
    toks = _tokens(name)
    for i in range(len(toks) - 1, 0, -1):
        family = _FUEL_TOKEN_FAMILY.get(toks[i])
        if family is not None:
            return "_".join(toks[:i]), family
    return None


def _scalar(value: Any) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def implied_efficiencies(planning: dict[str, Any]) -> list[tuple[str, str, float]]:
    """``(generator, fuel, η)`` of every unit with a scalar heat rate and a
    fuel with a scalar ``heat_content`` (both > 0)."""
    system = planning.get("system", {}) or {}
    by_uid: dict[int, dict[str, Any]] = {}
    by_name: dict[str, dict[str, Any]] = {}
    for fuel in system.get("fuel_array", []) or []:
        if not isinstance(fuel, dict):
            continue
        if isinstance(fuel.get("uid"), int):
            by_uid[fuel["uid"]] = fuel
        if fuel.get("name") is not None:
            by_name[str(fuel["name"])] = fuel
    out: list[tuple[str, str, float]] = []
    for gen in system.get("generator_array", []) or []:
        if not isinstance(gen, dict):
            continue
        ref = gen.get("fuel")
        if isinstance(ref, dict):
            ref = ref.get("uid", ref.get("name"))
        if isinstance(ref, bool):
            continue
        fuel = by_uid.get(ref) if isinstance(ref, int) else by_name.get(str(ref))
        if fuel is None:
            continue
        heat_rate = _scalar(gen.get("heat_rate"))
        heat = _scalar(fuel.get("heat_content"))
        if heat_rate is None or heat is None or heat_rate <= 0.0 or heat <= 0.0:
            continue
        eta = _MWH_GJ / (heat_rate * heat)
        out.append((str(gen.get("name", "")), str(fuel.get("name", "")), eta))
    return out


def check_heat_content(planning: dict[str, Any]) -> list[HeatContentFinding]:
    """Implausible implied efficiencies of ``planning`` (see module doc)."""
    rows = implied_efficiencies(planning)
    findings: list[HeatContentFinding] = []
    for gen, fuel, eta in rows:
        if eta > ETA_MAX:
            findings.append(
                HeatContentFinding("eta_high", gen, fuel, eta, f"> {ETA_MAX:.2f}")
            )
        elif eta < ETA_MIN:
            findings.append(
                HeatContentFinding("eta_low", gen, fuel, eta, f"< {ETA_MIN:.2f}")
            )
    machines: dict[str, dict[str, list[tuple[str, str, float]]]] = {}
    for gen, fuel, eta in rows:
        key = _machine_key(gen)
        if key is not None:
            machines.setdefault(key[0], {}).setdefault(key[1], []).append(
                (gen, fuel, eta)
            )
    for machine, families in sorted(machines.items()):
        if len(families) < 2:
            continue
        med = {
            f: statistics.median(e for *_, e in units) for f, units in families.items()
        }
        hi = max(med, key=med.__getitem__)
        lo = min(med, key=med.__getitem__)
        if med[hi] <= DUAL_FUEL_RATIO * med[lo]:
            continue
        gen, fuel, eta = families[lo][0]
        findings.append(
            HeatContentFinding(
                "dual_fuel",
                gen,
                fuel,
                eta,
                f"{machine}: {lo} {med[lo]:.1%} vs {hi} {med[hi]:.1%} "
                f"(ratio > {DUAL_FUEL_RATIO:.2f}); check the fuel unit of "
                f"heat_content",
            )
        )
    if findings:
        sample = "; ".join(
            f"{f.kind} {f.generator} [{f.fuel}] eta={f.efficiency:.1%}"
            + (f" ({f.detail})" if f.kind == "dual_fuel" else "")
            for f in findings[:_LOG_SAMPLE]
        )
        logger.warning(
            "heat_content check: %d implausible implied efficiencies "
            "(heat_rate x heat_content in another fuel unit?) — %s%s",
            len(findings),
            sample,
            " …" if len(findings) > _LOG_SAMPLE else "",
        )
    return findings


__all__ = [
    "DUAL_FUEL_RATIO",
    "ETA_MAX",
    "ETA_MIN",
    "HeatContentFinding",
    "check_heat_content",
    "implied_efficiencies",
]
