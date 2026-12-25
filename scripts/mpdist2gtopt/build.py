# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A MATPOWER feeder as a gtopt LinDistFlow reconfiguration planning.

Mapping (one stage, one 1-hour block):

* bus -> ``Bus`` (``voltage`` = base kV, ``vmin_pu``/``vmax_pu`` from the
  case or the options; the slack is the reference at 1 p.u.);
* slack -> one ``Generator`` priced at ``energy_price`` $/MWh with a wide
  reactive range: with the loads fixed, the objective is
  ``energy_price x (load + losses)``, so the MIP minimises the losses;
* load -> ``Demand`` (``lmax`` MW, ``qload`` MVAr);
* branch -> ``Line`` (``resistance``/``reactance`` in ohms) that is
  ``switchable`` (every branch, the literature's switch set, or only the
  ties with ``switchable = "ties"``), with
  ``model_options.ldf_radiality``.

Active losses ``r P^2 / V^2`` use the piecewise loss model with
``loss_segments`` segments of the line rating, reactive-flow losses
``r Q^2 / V^2`` the LinDistFlow ``ldf_q_loss_segments``: together the
Baran-Wu loss ``r (P^2 + Q^2) / V^2`` at nominal voltage.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any

from .matpower import MpCase

#: Price of the substation energy [$/MWh]: the objective in $ then reads
#: as kW of supply (load + losses) for the 1-hour block.
ENERGY_PRICE = 1000.0


@dataclass(frozen=True)
class BuildOptions:
    """Knobs of the generated planning (defaults: the literature setup)."""

    loss_segments: int = 32
    q_loss_segments: int = 32
    #: ``all`` (every branch switchable) or ``ties`` (only the ties).
    switchable: str = "all"
    #: Line rating [MVA]; ``None`` = 1.1 x total apparent load.
    rating_mva: float | None = None
    vmin_pu: float | None = None
    vmax_pu: float | None = None
    radiality_form: str = "scf"
    big_m: str = "bounds"
    ac_check: str = "report"
    mip_gap_abs: float = 1e-4
    #: LP/MIP solver threads (0 = solver default).
    threads: int = 6
    energy_price: float = ENERGY_PRICE
    demand_fail_cost: float = 1.0e5


def default_rating(case: MpCase) -> float:
    """1.1 x the total apparent load [MVA] (any branch can carry it all)."""
    return 1.1 * math.hypot(case.load_kw, case.load_kvar) / 1000.0


def build_planning(case: MpCase, opts: BuildOptions | None = None) -> dict[str, Any]:
    """The gtopt planning dict of the reconfiguration problem."""
    opts = opts or BuildOptions()
    if opts.switchable not in ("all", "ties"):
        raise ValueError(f"switchable must be 'all' or 'ties', not {opts.switchable!r}")
    rating = opts.rating_mva if opts.rating_mva is not None else default_rating(case)
    slack = case.slack
    buses: list[dict[str, Any]] = []
    for b in case.buses:
        bus: dict[str, Any] = {
            "uid": b.bus_id,
            "name": f"b{b.bus_id}",
            "voltage": b.base_kv,
        }
        if b.bus_id == slack.bus_id:
            bus |= {"reference_theta": 0, "reference_voltage": 1.0}
        else:
            bus |= {
                "vmin_pu": opts.vmin_pu if opts.vmin_pu is not None else b.vmin,
                "vmax_pu": opts.vmax_pu if opts.vmax_pu is not None else b.vmax,
            }
        buses.append(bus)
    big = 10.0 * rating
    generators = [
        {
            "uid": 1,
            "name": "substation",
            "bus": f"b{slack.bus_id}",
            "gcost": opts.energy_price,
            "pmax": big,
            "qmin": -big,
            "qmax": big,
        }
    ]
    demands = [
        {
            "uid": b.bus_id,
            "name": f"d{b.bus_id}",
            "bus": f"b{b.bus_id}",
            "lmax": b.pd_kw / 1000.0,
            "qload": b.qd_kvar / 1000.0,
        }
        for b in case.buses
        if b.pd_kw or b.qd_kvar
    ]
    lines = []
    for br in case.branches:
        line: dict[str, Any] = {
            "uid": br.index,
            "name": f"l{br.index}",
            "bus_a": f"b{br.f_bus}",
            "bus_b": f"b{br.t_bus}",
            "voltage": slack.base_kv,
            "resistance": br.r_ohm,
            "reactance": br.x_ohm,
            "tmax_ab": rating,
            "tmax_ba": rating,
        }
        if opts.switchable == "all" or not br.in_service:
            line["switchable"] = True
        lines.append(line)
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "network_model": "lindistflow",
                "ldf_radiality": True,
                "ldf_radiality_form": opts.radiality_form,
                "ldf_big_m": opts.big_m,
                "line_losses_mode": "piecewise",
                "loss_segments": opts.loss_segments,
                "ldf_q_loss_segments": opts.q_loss_segments,
                "loss_thermal_cost": 0.0,
                "ldf_ac_check": opts.ac_check,
                "demand_fail_cost": opts.demand_fail_cost,
                "scale_objective": 1,
            },
            "solver_options": {
                "mip_gap": 0.0,
                "mip_gap_abs": opts.mip_gap_abs,
                "threads": opts.threads,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": f"{case.name}_recon",
            "bus_array": buses,
            "generator_array": generators,
            "demand_array": demands,
            "line_array": lines,
        },
    }
