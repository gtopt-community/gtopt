# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Energy-and-reserve dataset → gtopt day-ahead joint dispatch case.

The case is the deterministic day-ahead benchmark of the dataset: ``T``
hourly blocks of one stage, a DC power flow (Kirchhoff) with the branch
capacities, and one system-wide reserve zone with up and down
requirements.  Each generator offers up reserve (headroom ``p + r↑ ≤
Pmax``) and down reserve (footroom ``p − r↓ ≥ Pmin``) at its
``Up_reserve_cost`` / ``Dn_reserve_cost``, at most its ``Ramp_Limit``
(the hourly deliverable amount).  The bus duals are the energy prices and
the zone duals the reserve prices.

Not converted (the dataset's paper model, linear decision rules over a
scenario tree): the demand samples ``S``, the stage count ``K``, the AR
coefficient ``phi_1``, the lags ``L`` and the real-time ``Redispatch_Cost``.
The dataset gives no reserve requirement, so the requirement is an option
(:data:`DEFAULT_RESERVE`, a share of the hourly demand).
"""

from __future__ import annotations

import logging
import math
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning
from gtopt_shared.system_builder import (
    demand,
    element,
    generator,
    reserve_provision,
    reserve_zone,
)

from ercsv2gtopt._reader import DatasetError, ErDataset

logger = logging.getLogger(__name__)

#: Default up / down reserve requirement: 10 % of the hourly demand.
DEFAULT_RESERVE = "10%"

#: Name of the system-wide reserve zone.
ZONE = "system"


@dataclass
class CaseOptions:
    """Conversion options (see the CLI)."""

    name: str = "er_case"
    hours: int | None = None
    reserve_up: str = DEFAULT_RESERVE
    reserve_down: str = DEFAULT_RESERVE
    reserve_shortage_cost: float | None = None
    demand_fail_cost: float = 1000.0
    scale_objective: float = 1000.0
    base_mva: float = 100.0


def parse_requirement(spec: str, demand_mw: float) -> float:
    """``"10%"`` → 10 % of *demand_mw*; ``"25"`` → 25 MW."""
    text = str(spec).strip()
    try:
        if text.endswith("%"):
            value = float(text[:-1]) / 100.0 * demand_mw
        else:
            value = float(text)
    except ValueError as exc:
        raise ValueError(f"bad reserve requirement {spec!r} (MW or N%)") from exc
    if not math.isfinite(value):
        raise ValueError(f"non-finite reserve requirement {spec!r}")
    if value < 0:
        raise ValueError(f"negative reserve requirement {spec!r}")
    return value


def load_mw(data: ErDataset) -> dict[int, float]:
    """Load of each load id [MW]: ``Active_load``, else the base demand ``d0``."""
    out: dict[int, float] = {}
    missing = [ld for ld in data.loads if ld.mw is None]
    if missing:
        d0 = data.simulation.get("d0")
        if d0 is None or len(missing) != 1:
            raise DatasetError(
                "loads without Active_load need one load and simulation d0"
            )
    for ld in data.loads:
        out[ld.load_id] = ld.mw if ld.mw is not None else float(data.simulation["d0"])
    return out


def bus_name(bus: int) -> str:
    """gtopt name of dataset bus *bus*."""
    return f"b{bus}"


def build_case(data: ErDataset, opts: CaseOptions) -> dict[str, Any]:  # pylint: disable=too-many-locals
    """The gtopt planning dict of *data*."""
    # ``opts.hours or data.hours`` ignored --hours 0 and wrote an empty
    # block_array with count_block -1 for a negative T
    hours = opts.hours if opts.hours is not None else data.hours
    if hours < 1:
        source = "--hours" if opts.hours is not None else "simulation T"
        raise ValueError(f"{source} must be >= 1, got {hours}")
    loads = load_mw(data)
    total = sum(loads.values())
    urreq = parse_requirement(opts.reserve_up, total)
    drreq = parse_requirement(opts.reserve_down, total)
    shortage = (
        opts.reserve_shortage_cost
        if opts.reserve_shortage_cost is not None
        else opts.demand_fail_cost
    )
    ref = data.reference_buses[0] if data.reference_buses else data.buses[0]
    buses = [
        element(
            "bus_array",
            b,
            bus_name(b),
            **({"reference_theta": 0.0} if b == ref else {}),
        )
        for b in data.buses
    ]
    gens: list[dict[str, Any]] = []
    provs: list[dict[str, Any]] = []
    for g in data.gens:
        if g.pmax <= 0:
            logger.info("generator %d (bus %d): Max_gen 0, skipped", g.gen_id, g.bus)
            continue
        if g.ramp < g.pmax:
            logger.info(
                "generator %d: Ramp_Limit %.6g MW/h < Max_gen: inter-hour ramps "
                "are not modelled (constant demand), reserve offer capped",
                g.gen_id,
                g.ramp,
            )
        name = f"g{g.gen_id}"
        gens.append(
            generator(
                len(gens) + 1,
                name,
                bus_name(g.bus),
                pmin=g.pmin,
                pmax=g.pmax,
                capacity=g.pmax,
                gcost=g.energy_cost,
            )
        )
        offer = min(g.pmax, g.ramp)
        provs.append(
            reserve_provision(
                len(provs) + 1,
                f"r{g.gen_id}",
                name,
                [ZONE],
                urmax=offer,
                drmax=offer,
                ur_provision_factor=1.0,
                dr_provision_factor=1.0,
                urcost=g.up_cost,
                drcost=g.dn_cost,
            )
        )
    if any(g.redispatch_cost for g in data.gens):
        logger.info(
            "Redispatch_Cost is a real-time recourse cost of the paper's "
            "stochastic model: not used by the deterministic day-ahead case"
        )
    demands = [
        demand(i, f"d{ld.load_id}", bus_name(ld.bus), lmax=loads[ld.load_id])
        for i, ld in enumerate(data.loads, start=1)
    ]
    count: Counter[tuple[int, int]] = Counter()
    lines: list[dict[str, Any]] = []
    for br in data.branches:
        key = (br.from_bus, br.to_bus)
        count[key] += 1
        lines.append(
            element(
                "line_array",
                len(lines) + 1,
                f"l{br.from_bus}_{br.to_bus}_{count[key]}",
                bus_a=bus_name(br.from_bus),
                bus_b=bus_name(br.to_bus),
                reactance=br.reactance,
                tmax_ab=br.capacity,
                tmax_ba=br.capacity,
            )
        )
    zone = reserve_zone(
        1, ZONE, urreq=urreq, drreq=drreq, urcost=shortage, drcost=shortage
    )
    system = {
        "name": opts.name,
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
        "line_array": lines,
        "reserve_zone_array": [zone],
        "reserve_provision_array": provs,
    }
    simulation = {
        "block_array": [{"uid": t + 1, "duration": 1} for t in range(hours)],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": hours}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    }
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "line_losses_mode": "none",
            "demand_fail_cost": opts.demand_fail_cost,
            "scale_objective": opts.scale_objective,
            "ac_check_base_mva": opts.base_mva,
        },
    }
    logger.info(
        "%s: %d buses, %d lines, %d units, %d loads (%.6g MW), %d h, "
        "reserve up %.6g MW / down %.6g MW",
        opts.name,
        len(buses),
        len(lines),
        len(gens),
        len(demands),
        total,
        hours,
        urreq,
        drreq,
    )
    return {"options": options, "simulation": simulation, "system": system}


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
