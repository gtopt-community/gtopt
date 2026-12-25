# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Count the Ralco spill in its PCP daily budget (``--ralco-budget-spill``).

The PCP rows ``RALCOramp_max_e1`` / ``e2`` (``Hydro_MaxRampDay.csv``) cap
the daily ENERGY of the Ralco units: ``Σ_day gen <= RHS Day``.  The budget
is the day's inflow plus an allowed net drawdown of the lake, times the
efficiency, so it stands for a limit on the water that leaves the lake.
The row only sees the turbines: the spill is a leak around it.

With the option on, the spill enters the row at the energy the same water
would give in the turbines::

    Σ_day (gen + pf · spill) · Δt <= RHS Day

``pf`` [MW/(m³/s)] is the mean ``production_factor`` of the units of the
row and ``spill`` [m³/s] the reservoir's own drain plus the flow of its
``Vert_*`` waterways.  The ecological flow arc (``Caudal_Eco_Ralco``) is an
obligation, not a leak, and is not counted.  The PLP converter has the same
rule: ``plp2gtopt --ralco-net-drawdown``.

Off by default: PLEXOS writes the rows on the generation only.
"""

from __future__ import annotations

import logging
import re
from typing import Any, Mapping

logger = logging.getLogger(__name__)

_ROW_RE = re.compile(r"^RALCOramp_max_", re.IGNORECASE)
_GEN_RE = re.compile(r'generator\("(?P<name>[^"]+)"\)\.generation')
_SPILL_ARC_PREFIX = "vert_"


def _peak(value: Any) -> float | None:
    """Largest number of a scalar / nested-list field (None: no number)."""
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list):
        peaks = [p for p in map(_peak, value) if p is not None]
        return max(peaks) if peaks else None
    return None


def _spill_refs(system: Mapping[str, Any], reservoir: Mapping[str, Any]) -> list[str]:
    """AMPL references of every spill flow [m³/s] that leaves ``reservoir``."""
    refs: list[str] = []
    capacity = _peak(reservoir.get("spillway_capacity"))
    if reservoir.get("spillway_cost") is not None and capacity != 0.0:
        refs.append(f'reservoir("{reservoir["name"]}").spill')
    for arc in system.get("waterway_array") or []:
        if (
            arc.get("junction_a") == reservoir.get("junction")
            and str(arc["name"]).lower().startswith(_SPILL_ARC_PREFIX)
            and _peak(arc.get("fmax")) != 0.0
        ):
            refs.append(f'waterway("{arc["name"]}").flow')
    return refs


def _row_units(
    system: Mapping[str, Any], expression: str
) -> tuple[str | None, list[float]]:
    """Reservoir name and production factors of the units of a budget row."""
    names = {m.group("name") for m in _GEN_RE.finditer(expression)}
    reservoir: str | None = None
    factors: list[float] = []
    for turbine in system.get("turbine_array") or []:
        factor = _peak(turbine.get("production_factor"))
        if turbine.get("generator") not in names or not factor or factor <= 0.0:
            continue
        factors.append(factor)
        reservoir = reservoir or turbine.get("main_reservoir")
    return reservoir, factors


def apply_ralco_budget_spill(system: dict[str, Any]) -> list[str]:
    """Add the spill to the Ralco daily budget rows of ``system``, in place.

    Returns the names of the changed rows.  A row whose reservoir, factor or
    spill route is not found is left as it is, with a warning.
    """
    reservoirs = {r["name"]: r for r in system.get("reservoir_array") or []}
    changed: list[str] = []
    found = False
    for row in system.get("user_constraint_array") or []:
        if not _ROW_RE.match(str(row.get("name", ""))) or not row.get("daily_sum"):
            continue
        lhs, sep, rhs = str(row.get("expression", "")).rpartition("<=")
        if not sep or row.get("constraint_type") != "energy":
            continue
        found = True
        name, factors = _row_units(system, lhs)
        reservoir = reservoirs.get(name) if name is not None else None
        refs = _spill_refs(system, reservoir) if reservoir is not None else []
        if not refs:
            logger.warning(
                "--ralco-budget-spill: %s has no reservoir spill to count; "
                "row unchanged",
                row["name"],
            )
            continue
        factor = sum(factors) / len(factors)
        extra = "".join(f" + {factor!r} * {ref}" for ref in refs)
        row["expression"] = f"{lhs.rstrip()}{extra} <= {rhs.strip()}"
        row["description"] = (
            f"{row.get('description', '')} [--ralco-budget-spill: spill counted "
            f"at {factor:g} MW/(m3/s)]"
        ).strip()
        changed.append(str(row["name"]))
    if changed:
        logger.info(
            "--ralco-budget-spill: spill counted in %d daily budget row(s): %s",
            len(changed),
            ", ".join(changed),
        )
    elif not found:
        logger.warning("--ralco-budget-spill: the case has no RALCOramp_max_* row")
    return changed
