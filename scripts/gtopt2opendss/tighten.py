# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Iterative AC tightening of the LinDistFlow voltage limits.

LinDistFlow neglects the series losses in the voltage drop, so its far-
end voltages are optimistic: the AC power flow of the same decisions
sits a little lower.  One tightening step raises ``vmin_pu`` of every
bus where the AC voltage is below the LinDistFlow one by that gap::

    vmin_k+1 = max(vmin_k, vmin_0 + (v_ldf - v_ac) + extra)

(``vmin_0`` the original limit, so repeated steps do not compound the
same gap).  Re-solving gtopt with the tightened limits and checking AC
again converges in a few steps when the decisions settle.
"""

from __future__ import annotations

from typing import Any


def tighten_vmin(
    planning: dict[str, Any],
    vpu_ldf: dict[str, float],
    vpu_ac: dict[str, float],
    *,
    base_vmin: dict[str, float] | None = None,
    extra: float = 0.0,
    tol: float = 1e-5,
) -> dict[str, float]:
    """Raise ``vmin_pu`` in *planning* where AC < LinDistFlow.

    *base_vmin* maps bus name -> original ``vmin_pu``; when ``None`` the
    current limits are the base.  Returns ``{bus: new vmin_pu}`` for the
    buses changed.
    """
    changed: dict[str, float] = {}
    for bus in planning["system"].get("bus_array", []):
        name = str(bus["name"])
        vmin = bus.get("vmin_pu")
        v_ac = vpu_ac.get(name, vpu_ac.get(name.lower()))  # OpenDSS lowercases
        if vmin is None or name not in vpu_ldf or v_ac is None:
            continue
        gap = vpu_ldf[name] - v_ac
        if gap <= tol:
            continue
        base = (base_vmin or {}).get(name, float(vmin))
        new = round(max(float(vmin), base + gap + extra), 6)
        if new > float(vmin):
            bus["vmin_pu"] = new
            changed[name] = new
    return changed


def tighten_vmax(
    planning: dict[str, Any],
    vpu_ldf: dict[str, float],
    vpu_ac: dict[str, float],
    *,
    base_vmax: dict[str, float] | None = None,
    extra: float = 0.0,
    tol: float = 1e-5,
) -> dict[str, float]:
    """Lower ``vmax_pu`` in *planning* where AC > LinDistFlow.

    The mirror of :func:`tighten_vmin` for overvoltage (a regulator that
    boosts for the optimistic LinDistFlow drop, or reverse flow from
    PV): ``vmax_k+1 = min(vmax_k, vmax_0 - (v_ac - v_ldf) - extra)``.
    Returns ``{bus: new vmax_pu}`` for the buses changed.
    """
    changed: dict[str, float] = {}
    for bus in planning["system"].get("bus_array", []):
        name = str(bus["name"])
        vmax = bus.get("vmax_pu")
        v_ac = vpu_ac.get(name, vpu_ac.get(name.lower()))
        if vmax is None or name not in vpu_ldf or v_ac is None:
            continue
        gap = v_ac - vpu_ldf[name]
        if gap <= tol:
            continue
        base = (base_vmax or {}).get(name, float(vmax))
        new = round(min(float(vmax), base - gap - extra), 6)
        if new < float(vmax):
            bus["vmax_pu"] = new
            changed[name] = new
    return changed
