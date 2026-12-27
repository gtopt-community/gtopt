# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fuels and gas / LNG tanks of the PCP week in a ``--base pcp`` daily case.

The PCP case is ONE stage of 168 hours; the daily case has one stage per
day and then the PLP months.  Three things change with that:

* **Gas / LNG tanks** (``plexos2gtopt --gas-bands-as-tanks``, inflexible
  LNG cargoes) are reservoirs whose turbines feed fuel-burning units.  The
  PLP hydro model replaces the PCP reservoirs, so the tanks are carried
  over on their own (:func:`add_gas_tanks`), active in the PCP week only.
  Without them their units would burn gas already paid for (fuel price 0)
  with no limit.
* **``Fuel.max_offtake``** is an energy budget per STAGE: the weekly budget
  is split over the days of the week (by hours), and the later stages get a
  bound no unit can reach (the PLP availability rules there).
* **``Fuel.price``** is paid on top of ``Generator.gcost``, while the PLP
  ``gcost`` is the whole variable cost (fuel included).  On the later
  stages the price is therefore 0 and ``gcost`` carries the fuel of the
  units without a PLP counterpart (:func:`later_fuel_costs`).
"""

from __future__ import annotations

import copy
from collections.abc import Callable, Mapping, Sequence
from typing import Any

import numpy as np

#: PCP arrays a gas tank is made of, with their reference to the tank's
#: junction / reservoir.
TANK_ARRAYS = ("junction_array", "reservoir_array", "turbine_array", "flow_array")

#: ``later`` schedules: ``(class, element name, field) -> value per block``.
LaterMap = dict[tuple[str, str, str], np.ndarray]
HourlyFn = Callable[[Any, int], "np.ndarray | None"]


def _num(value: Any) -> float | None:
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return float(value)
    return None


def find_gas_tanks(system: Mapping[str, Any]) -> list[str]:
    """Reservoirs whose every turbine feeds a fuel-burning generator."""
    burns = {
        str(g["name"])
        for g in system.get("generator_array", [])
        if g.get("fuel") is not None
    }
    users: dict[str, list[str]] = {}
    for t in system.get("turbine_array", []):
        tank = t.get("main_reservoir") or t.get("junction_a")
        if tank is not None:
            users.setdefault(str(tank), []).append(str(t.get("generator")))
    return [
        str(r["name"])
        for r in system.get("reservoir_array", [])
        if users.get(str(r["name"])) and all(g in burns for g in users[str(r["name"])])
    ]


def tank_elements(
    system: Mapping[str, Any], tanks: Sequence[str]
) -> dict[str, list[dict[str, Any]]]:
    """Deep copies of the elements of *tanks*, per array."""
    names = set(tanks)
    juncs = {
        str(r.get("junction"))
        for r in system.get("reservoir_array", [])
        if str(r["name"]) in names
    }

    def _mine(arr: str, e: Mapping[str, Any]) -> bool:
        if arr == "reservoir_array":
            return str(e["name"]) in names
        if arr == "junction_array":
            return str(e["name"]) in juncs
        if arr == "turbine_array":
            return (
                str(e.get("main_reservoir")) in names
                or str(e.get("junction_a")) in juncs
            )
        return str(e.get("junction")) in juncs

    return {
        arr: [copy.deepcopy(e) for e in system.get(arr, []) if _mine(arr, e)]
        for arr in TANK_ARRAYS
    }


def _leaf(value: Any) -> list[Any] | None:
    """The innermost single list of ``[..[v1, v2, ...]..]`` (None: no list)."""
    while isinstance(value, list) and len(value) == 1 and isinstance(value[0], list):
        value = value[0]
    if isinstance(value, list) and not any(isinstance(v, list) for v in value):
        return value
    return None


def _by_stage(
    week: Sequence[float], blocks_per_stage: Sequence[int], later: float = 0.0
) -> list[list[float]]:
    """The hourly *week* cut into stages; *later* on the later stages."""
    out: list[list[float]] = []
    k = 0
    for n in blocks_per_stage:
        row = [float(v) for v in week[k : k + n]]
        out.append(row + [later] * (n - len(row)))
        k += n
    return out


def add_gas_tanks(
    base: dict[str, Any],
    elements: Mapping[str, Sequence[dict[str, Any]]],
    blocks_per_stage: Sequence[int],
    n_week_stages: int,
    n_scenarios: int,
) -> dict[str, int]:
    """Append the tank *elements* to *base*, binding in the PCP week only.

    Fresh uids (references are by name in a PCP case); the hourly week
    schedules (``emax``, ``discharge``) are cut into the daily stages.  A
    turbine and its generator must share their active schedule, so the tanks
    exist in every stage: after the week the cargoes and purchases stop and
    a free ``<tank>_after_week`` supply keeps the tank out of the dispatch
    (the PLP cost and availability of the units rule there).
    Returns the number of elements added per array.
    """
    n_hours = sum(blocks_per_stage[:n_week_stages])
    active = [1] * n_week_stages + [0] * (len(blocks_per_stage) - n_week_stages)
    added: dict[str, int] = {}
    for arr, elems in elements.items():
        have = base.setdefault(arr, [])
        names = {str(e["name"]) for e in have}
        uid = max((int(e["uid"]) for e in have), default=0)
        for e in elems:
            if str(e["name"]) in names:
                raise ValueError(f"gas tank element {e['name']!r} already in {arr}")
            uid += 1
            e["uid"] = uid
            if arr == "flow_array":
                e["active"] = list(active)
            for k, v in list(e.items()):
                week = _leaf(v) if k != "active" else None
                if week is None:
                    continue
                if len(week) != n_hours:
                    raise ValueError(
                        f"gas tank {e['name']}.{k}: {len(week)} values, "
                        f"{n_hours} hours in the PCP week"
                    )
                peak = max(map(float, week)) if k == "emax" else 0.0
                rows = _by_stage(week, blocks_per_stage, peak)
                e[k] = [rows] * n_scenarios if k == "discharge" else rows
            have.append(e)
        added[arr] = len(elems)
    flows = base.setdefault("flow_array", [])
    last = max((int(e["uid"]) for e in flows), default=0)
    for n, tank in enumerate(elements.get("reservoir_array", []), start=1):
        flows.append(
            {
                "uid": last + n,
                "name": f"{tank['name']}_after_week",
                "junction": tank["junction"],
                "fcost": 0.0,
                "active": [1 - a for a in active],
            }
        )
    return added


def later_fuel_costs(
    system: Mapping[str, Any],
    later: LaterMap,
    n_blocks: int,
    n_hours: int,
    hourly: HourlyFn,
) -> list[str]:
    """Make ``gcost`` the whole variable cost on the later stages.

    Adds ``("Fuel", f, "price") = 0`` for every priced fuel and, for the
    units with no PLP ``gcost`` in *later*, ``gcost`` = week-mean fuel price
    x heat rate + the PCP ``gcost``.  Returns those units.
    """
    price: dict[str, float] = {}
    for f in system.get("fuel_array", []):
        v = hourly(f.get("price"), n_hours)
        if v is None:
            continue
        price[str(f["name"])] = float(np.nanmean(v)) if v.size else 0.0
        price[str(f["uid"])] = price[str(f["name"])]
        if np.any(np.nan_to_num(v) != 0.0):
            later[("Fuel", str(f["name"]), "price")] = np.zeros(n_blocks)
    own: list[str] = []
    for g in system.get("generator_array", []):
        key = ("Generator", str(g["name"]), "gcost")
        p = price.get(str(g.get("fuel")), 0.0)
        hr = _num(g.get("heat_rate")) or 0.0
        if g.get("fuel") is None or key in later or p * hr == 0.0:
            continue
        vom = hourly(g.get("gcost"), n_hours)
        base = float(np.nanmean(vom)) if vom is not None and vom.size else 0.0
        g.setdefault("gcost", 0.0)
        later[key] = np.full(n_blocks, base + p * hr)
        own.append(str(g["name"]))
    return own


def stage_offtake(
    system: Mapping[str, Any],
    later: LaterMap,
    stage_hours: Sequence[float],
    n_week_stages: int,
    hourly: HourlyFn,
    n_blocks: int = 0,
) -> list[str]:
    """Turn the weekly ``max_offtake`` / ``min_offtake`` into per-stage ones.

    Week: budget x stage hours / week hours.  Later stages: ``max_offtake``
    is a bound above what the units can burn (heat rate x peak pmax x
    hours) and ``min_offtake`` is 0.  A daily cap (``max_offtake_day``) is
    a rate: it keeps its hours of the week and gets the same kind of bound
    in the *n_blocks* blocks after it; the daily cap of a fuel group too,
    with the weighted burn of its fuels.  Returns the fuels and groups
    changed.
    """
    n_hours = int(round(sum(stage_hours[:n_week_stages])))
    burn: dict[str, float] = {}
    for g in system.get("generator_array", []):
        hr = _num(g.get("heat_rate"))
        if g.get("fuel") is None or hr is None:
            continue
        v = hourly(g.get("pmax"), n_hours)
        peak = float(np.nanmax(v)) if v is not None and v.size else 0.0
        lt = later.get(("Generator", str(g["name"]), "pmax"))
        if lt is not None and np.isfinite(lt).any():
            peak = max(peak, float(np.nanmax(lt)))
        burn[str(g["fuel"])] = burn.get(str(g["fuel"]), 0.0) + hr * peak
    changed: list[str] = []
    for f in system.get("fuel_array", []):
        rate = burn.get(str(f["name"]), 0.0) + burn.get(str(f["uid"]), 0.0)
        for k in ("max_offtake", "min_offtake"):
            v = f.get(k)
            leaf = _leaf(v)
            budget = _num(v if leaf is None else leaf[0] if len(leaf) == 1 else None)
            if budget is None:
                continue
            f[k] = [budget * h / n_hours for h in stage_hours[:n_week_stages]] + [
                (1.01 * rate * h + 1.0) if k == "max_offtake" else 0.0
                for h in stage_hours[n_week_stages:]
            ]
            changed.append(str(f["name"]))
        if f.get("max_offtake_day") is not None:
            # A daily cap of the PCP week: later blocks get a rate above
            # what the units can burn [fuel unit/day].
            later[("Fuel", str(f["name"]), "max_offtake_day")] = np.full(
                n_blocks, 24.0 * 1.01 * rate + 1.0
            )
            changed.append(str(f["name"]))
    both: dict[str, float] = {}
    for f in system.get("fuel_array", []):
        total = burn.get(str(f["name"]), 0.0) + burn.get(str(f["uid"]), 0.0)
        both[str(f["name"])] = both[str(f["uid"])] = total
    for group in system.get("fuel_group_array", []):
        if group.get("max_offtake_day") is None:
            continue
        members = group.get("fuels") or []
        weights = group.get("coefficients") or [1.0] * len(members)
        rate = sum(
            float(w) * both.get(str(m), 0.0)
            for m, w in zip(members, weights, strict=True)
        )
        later[("FuelGroup", str(group["name"]), "max_offtake_day")] = np.full(
            n_blocks, 24.0 * 1.01 * rate + 1.0
        )
        changed.append(str(group["name"]))
    return sorted(set(changed))
