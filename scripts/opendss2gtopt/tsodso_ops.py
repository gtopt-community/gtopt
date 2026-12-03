# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operating constraints of Moradi-Sepahvand et al. (2023) for the T&D bench.

Opt-in (``opendss2gtopt-bench-tsodso --paper-ops``).  Adds to the
transmission system of :mod:`opendss2gtopt.bench_tsodso` the paper's

- thermal ramp limits with the flexible-ramp reserve, eq. (2d)::

      P_h + R_h - P_{h-1} <= RU,   P_{h-1} + R_h - P_h <= RD

- flexible-ramp reserve bounds and requirement, eqs. (4a)-(4c)::

      0 <= R_h <= P_h,   R_h + P_h <= Pmax,
      sum_i R_h >= 3 % x load_h + 5 % x Wf_h x sum_w Pw

  priced at ``chi x Cg^{s=1}`` per MWh of reserve (eq. 1c, chi = 10 %);

- the per-stage wind-curtailment cap, eq. (3e)::

      sum_{w,h} PC_{w,h} <= beta x sum_{w,h} Wf_h x Pw,   beta = 35 %

  (an unweighted sum over the representative hours, as written);

- the BES charge/discharge exclusivity of eqs. (5c)-(5d) (binary mode,
  gtopt ``Battery.commitment`` + ``exclusive_charge_discharge``).

Everything maps onto existing gtopt elements: one ``DecisionVariable``
per thermal unit and block for R (``cost_type = power``), one block-state
accumulator per stage for the curtailment sum, and raw user constraints.
Unit commitment is not added: every unit has ``Pmin = 0`` in the data,
so the commitment binaries of eqs. (2a)-(2c) are redundant.
"""

from __future__ import annotations

from typing import Any

RESERVE_LOAD = 0.03  # eq. (4c): 3 % of the expected load
RESERVE_WIND = 0.05  # eq. (4c): 5 % of the expected wind output
CHI = 0.10  # eq. (1c): reserve cost factor on the first cost segment
BETA = 0.35  # eq. (3e): curtailment cap per stage
CURT = "curt_acc"


def _num(v: Any) -> float:
    try:
        return float(v)
    except (TypeError, ValueError):
        return 0.0


def thermal_units(system: dict[str, Any]) -> dict[str, list[str]]:
    """Bus name -> segment generator names (``g<bus>_s1..s3``)."""
    out: dict[str, list[str]] = {}
    for g in system["generator_array"]:
        if g.get("type") == "wind":
            continue
        out.setdefault(g["bus"], []).append(g["name"])
    return out


def _stage_blocks(sim: dict[str, Any]) -> list[list[int]]:
    blocks = sim["block_array"]
    return [
        [
            int(blocks[k]["uid"])
            for k in range(st["first_block"], st["first_block"] + st["count_block"])
        ]
        for st in sim["stage_array"]
    ]


def _load(system: dict[str, Any], s: int, k: int) -> float:
    return sum(float(d["lmax"][s][k]) for d in system["demand_array"])


def add_paper_operation(
    system: dict[str, Any],
    sim: dict[str, Any],
    *,
    ramp: dict[str, float],
    pmax: dict[str, float],
    cost1: dict[str, float],
    wind_factor: list[float],
) -> dict[str, int]:
    """Add eqs. (2d), (3e), (4a)-(4c) and (5c)-(5d) to *system* in place.

    *ramp*, *pmax*, *cost1* are keyed by thermal bus name (``b<n>``);
    *wind_factor* is Wf_h of the representative hours (one stage).
    Returns the number of added decision variables and constraints.
    """
    units = thermal_units(system)
    wind = [g["name"] for g in system["generator_array"] if g.get("type") == "wind"]
    stages = _stage_blocks(sim)
    dvs: list[dict[str, Any]] = list(system.get("decision_variable_array", []))
    ucs: list[dict[str, Any]] = list(system.get("user_constraint_array", []))

    def dv(name: str, **kw: Any) -> None:
        dvs.append({"uid": len(dvs) + 1, "name": name, **kw})

    def uc(name: str, expr: str) -> None:
        ucs.append(
            {
                "uid": len(ucs) + 1,
                "name": name,
                "constraint_type": "raw",
                "expression": expr,
            }
        )

    n_uc = len(ucs)
    for bus, segs in units.items():
        gen = " + ".join(f"generator('{g}').generation" for g in segs)
        prev = " + ".join(f"generator('{g}').generation_prev" for g in segs)
        r = f"decision_variable('frr_{bus}').value"
        dv(f"frr_{bus}", cost=CHI * cost1[bus], cost_type="power")
        uc(f"frr_le_p_{bus}", f"{r} - ({gen}) <= 0")  # (4a)
        uc(f"frr_head_{bus}", f"{r} + {gen} <= {pmax[bus]:.6f}")  # (4b)
        if ramp.get(bus, 0.0) <= 0.0:
            continue
        for s, blk in enumerate(stages):
            dom = f"for(stage = {s + 1}, block in {blk[1]}..{blk[-1]})"
            ru = f"{ramp[bus]:.6f}"
            uc(f"ramp_up_{bus}_t{s + 1}", f"{gen} + {r} - ({prev}) <= {ru}, {dom}")
            uc(f"ramp_dn_{bus}_t{s + 1}", f"{prev} + {r} - ({gen}) <= {ru}, {dom}")
    reserve = " + ".join(f"decision_variable('frr_{b}').value" for b in units)
    caps = " + ".join(f"generator('{w}').capainst" for w in wind)
    gens = " + ".join(f"generator('{w}').generation" for w in wind)
    acc = f"decision_variable('{CURT}').value"
    dv(CURT)  # running sum of the stage curtailment (>= 0)
    wf_sum = sum(wind_factor)
    for s, blk in enumerate(stages):
        for k, b in enumerate(blk):
            at = f"for(stage = {s + 1}, block = {b})"
            req = RESERVE_LOAD * _load(system, s, k)
            wf = wind_factor[k]
            uc(  # (4c)
                f"frr_req_t{s + 1}_h{k + 1}",
                f"{reserve} - {RESERVE_WIND * wf:.9f} * ({caps}) >= {req:.6f}, {at}",
            )
            # running sum of PC = Wf x Pw - P over the stage's hours
            lag = "" if k == 0 else f" - prev({acc})"
            uc(
                f"curt_t{s + 1}_h{k + 1}",
                f"{acc}{lag} - {wf:.9f} * ({caps}) + {gens} = 0, {at}",
            )
        uc(  # (3e)
            f"curt_cap_t{s + 1}",
            f"{acc} - {BETA * wf_sum:.9f} * ({caps}) <= 0, "
            f"for(stage = {s + 1}, block = {blk[-1]})",
        )
    for bat in system.get("battery_array", []):  # (5c)-(5d)
        bat["commitment"] = True
        bat["exclusive_charge_discharge"] = True
    system["decision_variable_array"] = dvs
    system["user_constraint_array"] = ucs
    return {"decision_variables": len(dvs), "user_constraints": len(ucs) - n_uc}
