# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CCUC PDF tables → gtopt lossy unit-commitment + N-1 reserve case.

Mapping (Saltos-Rodríguez, Hinojosa, Arroyo, Gutiérrez-Alcaraz & Gil,
IEEE DataPort ``10.21227/1pp0-9032``):

* Tables 1–3 → ``Generator`` + ``Commitment`` (variable/fixed cost,
  start-up/shut-down cost, min up/down times, ramps, initial state and
  remaining initial up/down lock-in via ``fixed_status``).
* Table 4 → ``Line`` (per-unit ``resistance`` / ``reactance`` on 100 MVA,
  ``tmax = F_l``) with PWL losses (``piecewise`` LP segments by
  default, or ``tangent_signed_flow`` secants, or ``none``).
* Tables 5–6 → 24 hourly ``Demand`` profiles per loaded bus.
* Generator N-1 reserve → system ``ReserveZone`` with
  ``contingency_generators`` = all units (up-reserve ≥ largest online unit)
  plus optional ``--reserve-pct`` of hourly load; ``ReserveProvision``
  per unit (``urmax = R_i^up``, ``drmax = R_i^dn``, offer costs).
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning
from gtopt_shared.system_builder import (
    check_commitment_pmin,
    commitment,
    demand,
    element,
    generator,
    reserve_provision,
    reserve_zone,
)

from ccucpdf2gtopt._reader import CcucData

logger = logging.getLogger(__name__)

ZONE = "system"


@dataclass
class CaseOptions:
    """Conversion options (see the CLI)."""

    name: str = "ccuc_losses"
    hours: int = 24
    losses: str = "piecewise"
    loss_segments: int = 4
    reserve: bool = True
    reserve_pct: float = 0.0
    contingency_mode: str = "off"
    relax_uc: bool = False
    demand_fail_cost: float = 1000.0
    scale_objective: float = 1000.0


def build_case(data: CcucData, opts: CaseOptions) -> dict[str, Any]:  # pylint: disable=too-many-locals
    """Return the gtopt planning dict of the CCUC case."""
    if opts.losses not in ("piecewise", "tangent", "none"):
        raise ValueError("losses must be 'piecewise', 'tangent' or 'none'")
    if opts.contingency_mode not in ("off", "report", "preventive"):
        raise ValueError("contingency_mode must be 'off', 'report' or 'preventive'")
    n_hours = data.n_hours
    if opts.hours < 1 or opts.hours > n_hours:
        raise ValueError(f"hours must be in 1..{n_hours} (got {opts.hours})")
    hours = opts.hours

    bus_arr = [
        element(
            "bus_array",
            b,
            f"b{b}",
            **({"reference_theta": 0.0} if b == 1 else {}),
        )
        for b in range(1, data.n_buses + 1)
    ]

    gens: list[dict[str, Any]] = []
    ucs: list[dict[str, Any]] = []
    provs: list[dict[str, Any]] = []
    unit_names: list[str] = []
    for e, t, ini in zip(
        data.units_econ, data.units_tech, data.units_init, strict=True
    ):
        name = f"u{e.unit}"
        unit_names.append(name)
        gens.append(
            generator(
                e.unit,
                name,
                f"b{e.bus}",
                pmin=0.0,
                pmax=t.pmax,
                capacity=t.pmax,
                gcost=e.var_cost,
            )
        )
        online = ini.p0 > 0.0
        n_lock = (
            max(0, ini.min_up - ini.hours_on)
            if online
            else max(0, ini.min_dn - ini.hours_off)
        )
        fields: dict[str, Any] = {
            "pmin": t.pmin,
            "noload_cost": e.fixed_cost,
            "startup_cost": e.startup_cost,
            "shutdown_cost": e.shutdown_cost,
            "min_up_time": ini.min_up,
            "min_down_time": ini.min_dn,
            "ramp_up": t.ramp_up,
            "ramp_down": t.ramp_dn,
            "startup_ramp": t.su_ramp,
            "shutdown_ramp": t.sd_ramp,
            "initial_status": 1 if online else 0,
            "initial_power": ini.p0,
            "initial_hours": ini.hours_on if online else ini.hours_off,
        }
        if n_lock > 0:
            locked = min(n_lock, hours)
            pin = 1.0 if online else 0.0
            fields["fixed_status"] = [
                [pin if h < locked else -1.0 for h in range(hours)]
            ]
        if opts.relax_uc:
            fields["relax"] = True
        ucs.append(commitment(len(ucs) + 1, f"uc_{name}", name, **fields))
        if opts.reserve:
            provs.append(
                reserve_provision(
                    len(provs) + 1,
                    f"rsv_{name}",
                    name,
                    [ZONE],
                    urmax=t.rup_max,
                    drmax=t.rdn_max,
                    ur_provision_factor=1.0,
                    dr_provision_factor=1.0,
                    urcost=e.up_cost,
                    drcost=e.dn_cost,
                )
            )

    dems: list[dict[str, Any]] = []
    total_load = [0.0] * hours
    for i, b in enumerate(data.load_buses, 1):
        prof = data.load_profile(b)[:hours]
        for h, v in enumerate(prof):
            total_load[h] += v
        dems.append(
            demand(
                i,
                f"d{b}",
                f"b{b}",
                lmax=[prof],
                fcost=opts.demand_fail_cost,
            )
        )

    lines: list[dict[str, Any]] = []
    ctgs: list[dict[str, Any]] = []
    for ln in data.lines:
        name = f"l{ln.line}_{ln.bus_from}_{ln.bus_to}"
        lines.append(
            element(
                "line_array",
                ln.line,
                name,
                bus_a=f"b{ln.bus_from}",
                bus_b=f"b{ln.bus_to}",
                resistance=ln.r,
                reactance=ln.x,
                tmax_ab=ln.fmax,
                tmax_ba=ln.fmax,
            )
        )
        if opts.contingency_mode != "off":
            ctgs.append(
                element(
                    "contingency_array",
                    len(ctgs) + 1,
                    f"n1_{name}",
                    lines=[name],
                    rating="normal",
                )
            )

    system: dict[str, Any] = {
        "name": opts.name,
        "bus_array": bus_arr,
        "generator_array": gens,
        "demand_array": dems,
        "line_array": lines,
        "commitment_array": ucs,
    }
    if opts.reserve:
        zone = reserve_zone(
            1,
            ZONE,
            contingency_generators=unit_names,
            urreq_planes=[{"alpha": 0.0, "contingency_coef": 1.0}],
            urcost=opts.demand_fail_cost,
            drcost=opts.demand_fail_cost,
        )
        if opts.reserve_pct > 0.0:
            zone["urreq"] = [[opts.reserve_pct / 100.0 * v for v in total_load]]
            zone["drreq"] = [[opts.reserve_pct / 100.0 * v for v in total_load]]
        system["reserve_zone_array"] = [zone]
        system["reserve_provision_array"] = provs
    if ctgs:
        system["contingency_array"] = ctgs

    check_commitment_pmin(system)
    loss_mode = {
        "piecewise": "piecewise",
        "tangent": "tangent_signed_flow",
        "none": "none",
    }[opts.losses]
    simulation = {
        "block_array": [{"uid": h + 1, "duration": 1} for h in range(hours)],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": hours, "chronological": True}
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "line_impedance_units": "pu",
            "ac_check_base_mva": 100.0,
            "line_losses_mode": loss_mode,
            "loss_segments": opts.loss_segments if opts.losses != "none" else 1,
            "line_losses_pwl": "secant",
            "demand_fail_cost": opts.demand_fail_cost,
            "scale_objective": opts.scale_objective,
            "contingency_mode": opts.contingency_mode,
            "contingency_rating": "normal",
        },
    }
    logger.info(
        "%s (%s): %d buses, %d lines, %d units (%d UC), %d loads, %d h, "
        "losses=%s (K=%d), reserve=%s (+%.2g%% load), contingency_mode=%s",
        opts.name,
        data.system,
        len(bus_arr),
        len(lines),
        len(gens),
        len(ucs),
        len(dems),
        hours,
        loss_mode,
        opts.loss_segments,
        opts.reserve,
        opts.reserve_pct,
        opts.contingency_mode,
    )
    return {"options": options, "simulation": simulation, "system": system}


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
