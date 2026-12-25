# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""300-bus energy + reserve pricing dataset → gtopt security-constrained case.

Mapping (Ribeiro, Street, Arroyo & Moreno, 2025, arXiv:2505.24159, eqs.
15–31; IEEE DataPort ``10.21227/fcqy-6y53``):

* ``gen_dispatch`` → ``Generator`` (``pmin = 0``, ``pmax = capacity = Pmax``,
  ``gcost = c_g``) + ``ReserveProvision`` (``urmax = Rupmax``,
  ``drmax = Rdnmax``, ``urcost = q_g_up``, ``drcost = q_g_dn``).
* ``dem_dispatch`` → elastic ``Demand`` (``lmax = D_max``, ``fcost = w``).
* ``flow_dispatch`` (822 arcs = 411 physical IEEE-300 branches × 2
  parallel circuits) → ``Line`` with MATPOWER ``case300`` per-unit
  reactance ``X`` and off-nominal ``tap_ratio``, ``tmax = rateA``.
* ``dem_dispatch`` reserve offers → ``ReserveProvision(demand=...)``
  (``urmax = Rdupmax``, ``drmax = Rddnmax``, ``urcost = q_dup``,
  ``drcost = q_ddn``).
* Generator N-1 contingency → system ``ReserveZone`` with
  ``contingency_generators`` = all 69 units and
  ``urreq_planes = [{contingency_coef: 1}]`` (up-reserve ≥ largest online
  unit output), except in ``--contingency-mode corrective`` where explicit
  ``Contingency`` elements enforce N-1 redispatch directly.
* Line / generator N-1 contingency → optional ``contingency_array`` /
  ``contingency_auto`` (``--contingency-mode report|preventive|corrective``).
  With ``corrective`` (and ``--contingency-minutes 0``), series-compensated
  branches (``X < 0``, e.g. IEEE 300 branch 1201→120) are supported via
  per-contingency DC angle copies.
"""

from __future__ import annotations

import csv
import logging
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

from sc3002gtopt._reader import Sc300Data

logger = logging.getLogger(__name__)

ZONE = "system"


@dataclass
class CaseOptions:
    """Conversion options (see the CLI)."""

    name: str = "fcqy300_reserve"
    reserve: bool = True
    contingency_mode: str = "off"
    contingency_auto: str = "none"
    contingency_minutes: float = 0.0
    scale_objective: float = 1000.0


def _branch_table(
    matpower_path: Path,
) -> dict[tuple[int, int], list[tuple[float, float]]]:
    """Read in-service MATPOWER branches ``(min_bus, max_bus) -> [(X, tap)]``."""
    from pandapower.converter.matpower.from_mpc import _m2ppc  # noqa: PLC0415

    ppc = _m2ppc(str(matpower_path))
    out: dict[tuple[int, int], list[tuple[float, float]]] = {}
    for row in ppc["branch"]:
        if row[10] < 0.5:
            continue
        a, b = int(row[0]) + 1, int(row[1]) + 1
        x = float(row[3])
        tap = float(row[8]) if row[8] != 0.0 else 1.0
        out.setdefault((min(a, b), max(a, b)), []).append((x, tap))
    return out


def build_case(
    data: Sc300Data, matpower_path: Path, opts: CaseOptions
) -> dict[str, Any]:
    """Return the gtopt planning dict of the 300-bus security case."""
    if opts.contingency_mode not in ("off", "report", "preventive", "corrective"):
        raise ValueError(
            "contingency_mode must be 'off', 'report', 'preventive' or 'corrective'"
        )
    if opts.contingency_auto not in ("none", "lines", "generators", "all"):
        raise ValueError(
            "contingency_auto must be 'none', 'lines', 'generators' or 'all'"
        )
    if opts.contingency_minutes < 0.0:
        raise ValueError("contingency_minutes must be >= 0")
    corrective = opts.contingency_mode == "corrective"
    zone_ids: list[int | str] = [] if corrective else [ZONE]
    branches = _branch_table(Path(matpower_path))
    buses = data.buses
    bus_arr = [
        element(
            "bus_array",
            i + 1,
            f"b{b}",
            **({"reference_theta": 0.0} if i == 0 else {}),
        )
        for i, b in enumerate(buses)
    ]

    gens: list[dict[str, Any]] = []
    provs: list[dict[str, Any]] = []
    gen_names: list[str] = []
    for g in data.gens:
        name = f"g{g.gen_id}"
        gen_names.append(name)
        gens.append(
            generator(
                g.gen_id,
                name,
                f"b{g.bus}",
                pmin=0.0,
                pmax=g.pmax,
                capacity=g.pmax,
                gcost=g.energy_cost,
            )
        )
        if opts.reserve:
            provs.append(
                reserve_provision(
                    len(provs) + 1,
                    f"rsv_{name}",
                    name,
                    zone_ids,
                    urmax=g.rup_max,
                    drmax=g.rdn_max,
                    ur_provision_factor=1.0,
                    dr_provision_factor=1.0,
                    urcost=g.up_cost,
                    drcost=g.dn_cost,
                )
            )

    dems = []
    for i, ld in enumerate(data.demands, 1):
        dems.append(
            demand(
                i,
                f"d{ld.bus}",
                f"b{ld.bus}",
                lmax=[[ld.dmax]],
                fcost=ld.utility,
            )
        )
        if opts.reserve and (ld.rup_max > 0.0 or ld.rdn_max > 0.0):
            provs.append(
                element(
                    "reserve_provision_array",
                    len(provs) + 1,
                    f"rsv_d{ld.bus}",
                    demand=f"d{ld.bus}",
                    reserve_zones=zone_ids,
                    urmax=ld.rup_max,
                    drmax=ld.rdn_max,
                    ur_provision_factor=1.0,
                    dr_provision_factor=1.0,
                    urcost=ld.up_cost,
                    drcost=ld.dn_cost,
                )
            )

    lines: list[dict[str, Any]] = []
    ctgs: list[dict[str, Any]] = []
    skipped_lodf = 0
    used_per_key: dict[tuple[int, int], int] = {}
    for arc in data.arcs:
        key = (min(arc.bus_from, arc.bus_to), max(arc.bus_from, arc.bus_to))
        cand = branches.get(key)
        if not cand:
            raise ValueError(
                f"arc {arc.arc_id} ({arc.bus_from}→{arc.bus_to}) not found "
                f"in MATPOWER case {matpower_path.name}"
            )
        k = used_per_key.get(key, 0)
        used_per_key[key] = k + 1
        if k == 0 and len(set(cand)) > 1:
            # The workbook arcs carry no circuit id: MATPOWER parallels of
            # one bus pair are taken in file order.  Harmless when they
            # are identical (both parallel pairs of case300, 9003-9006 and
            # 9002-9012); a pair that differs is flagged, not guessed.
            logger.warning(
                "buses %d-%d: %d MATPOWER parallels with different X / tap "
                "%s, paired with the workbook arcs in file order",
                key[0],
                key[1],
                len(cand),
                cand,
            )
        x, tap = cand[k % len(cand)]
        name = f"l{arc.arc_id}_{arc.bus_from}_{arc.bus_to}"
        lines.append(
            element(
                "line_array",
                arc.arc_id,
                name,
                bus_a=f"b{arc.bus_from}",
                bus_b=f"b{arc.bus_to}",
                reactance=x,
                tap_ratio=tap,
                tmax_ab=arc.rate_a,
                tmax_ba=arc.rate_a,
            )
        )
        if opts.contingency_mode != "off":
            if x <= 0.0 and not (corrective and opts.contingency_minutes == 0.0):
                skipped_lodf += 1
                logger.warning(
                    "arc %s (%d→%d) has non-positive reactance X=%g: excluded "
                    "from LODF contingency_array (kept in base network)",
                    name,
                    arc.bus_from,
                    arc.bus_to,
                    x,
                )
                continue
            ctgs.append(
                element(
                    "contingency_array",
                    len(ctgs) + 1,
                    f"n1_{name}",
                    lines=[name],
                    rating="normal",
                )
            )
    if skipped_lodf and opts.contingency_mode == "preventive":
        logger.warning(
            "%d non-positive-reactance arc(s) remain in the base topology; "
            "gtopt LODF screening rejects negative-reactance networks — use "
            "--contingency-mode off for this dataset",
            skipped_lodf,
        )

    system: dict[str, Any] = {
        "name": opts.name,
        "bus_array": bus_arr,
        "generator_array": gens,
        "demand_array": dems,
        "line_array": lines,
    }
    if opts.reserve:
        if not corrective:
            shortage = max((ld.utility for ld in data.demands), default=500.0)
            system["reserve_zone_array"] = [
                reserve_zone(
                    1,
                    ZONE,
                    contingency_generators=gen_names,
                    urreq_planes=[{"alpha": 0.0, "contingency_coef": 1.0}],
                    urcost=shortage,
                    drcost=shortage,
                )
            ]
        system["reserve_provision_array"] = provs
    if ctgs:
        system["contingency_array"] = ctgs

    simulation = {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }
    model_options: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "line_losses_mode": "none",
        "line_impedance_units": "pu",
        "ac_check_base_mva": 100.0,
        "demand_fail_cost": max((ld.utility for ld in data.demands), default=500.0),
        "scale_objective": opts.scale_objective,
        "dc_line_reactance_threshold": 1e-6,
        "tiny_reactance_rel_threshold": 0.0,
        "contingency_mode": opts.contingency_mode,
        "contingency_rating": "normal",
    }
    if opts.contingency_mode != "off":
        model_options["contingency_auto"] = opts.contingency_auto
    if corrective and opts.contingency_minutes > 0.0:
        model_options["contingency_corrective_minutes"] = opts.contingency_minutes
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": model_options,
    }
    logger.info(
        "%s: %d buses, %d arcs (%d MATPOWER branches × parallel circuits), "
        "%d generators, %d loads (%.2f MW max), reserve=%s, contingency_mode=%s",
        opts.name,
        len(bus_arr),
        len(lines),
        sum(len(v) for v in branches.values()),
        len(gens),
        len(dems),
        sum(ld.dmax for ld in data.demands),
        opts.reserve,
        opts.contingency_mode,
    )
    return {"options": options, "simulation": simulation, "system": system}


def reference_rows(data: Sc300Data) -> list[tuple[str, str, str, float]]:
    """Published reference rows ``(quantity, element, field, value)``."""
    out: list[tuple[str, str, str, float]] = []
    for label, vals in data.summary.items():
        for k, v in vals.items():
            out.append(("settlement", label, k, v))
    for g in data.gens:
        out.extend(
            [
                ("gen_pmax", f"g{g.gen_id}", "mw", g.pmax),
                ("gen_g0", f"g{g.gen_id}", "mw", g.g0),
                ("gen_rup0", f"g{g.gen_id}", "mw", g.rup0),
                ("gen_rdn0", f"g{g.gen_id}", "mw", g.rdn0),
            ]
        )
    for ld in data.demands:
        out.extend(
            [
                ("load_dmax", f"d{ld.bus}", "mw", ld.dmax),
                ("load_d0", f"d{ld.bus}", "mw", ld.d0),
                ("load_rup0", f"d{ld.bus}", "mw", ld.rup0),
                ("load_rdn0", f"d{ld.bus}", "mw", ld.rdn0),
            ]
        )
    for a in data.arcs:
        out.append(("arc_f0", f"l{a.arc_id}_{a.bus_from}_{a.bus_to}", "mw", a.f0))
    for p in data.prices:
        out.extend(
            [
                ("price_energy", f"b{p.bus}", "usd_per_mwh", p.p_energy),
                ("price_gen_up", f"b{p.bus}", "usd_per_mw", p.p_gen_up),
                ("price_gen_dn", f"b{p.bus}", "usd_per_mw", p.p_gen_dn),
                ("price_security", f"b{p.bus}", "usd_per_mw", p.p_security),
            ]
        )
    return out


def write_reference(data: Sc300Data, out_dir: Path, *, name: str | None = None) -> Path:
    """Write ``<out_dir>/<name>_reference.csv`` with the published results."""
    path = Path(out_dir) / f"{name or data.name}_reference.csv"
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["quantity", "element", "field", "value"])
        for q, el, fld, val in reference_rows(data):
            w.writerow([q, el, fld, f"{val:.10g}"])
    return path


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
