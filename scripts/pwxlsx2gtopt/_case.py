# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PowerWorld records → gtopt planning case.

Two operating points:

``opf`` (default)
    An economic dispatch / OPF case: every in-service generator with its
    ``Min MW`` / ``Max MW`` range and its ``cost`` column, every load,
    every closed line with its ``Lim A`` rating (0 = unlimited).  A unit
    whose base-case output is negative (an exchange equivalent, e.g. a
    border bus exporting to a neighbour) becomes a fixed export demand of
    that size, so the OPF cannot use it as a cheap import.

``powerworld``
    The solved base case of the "Pout" report, for the power-flow check:
    each bus injects its Pout net generation minus load minus the flow on
    the branches to buses outside the record set (ties the record set
    dropped), as fixed generators / demands, plus one slack unit.  Only
    the record lines that exist in the Pout report are kept.  The slack
    bus angle is the Pout one, so gtopt's angles equal PowerWorld's.

``--legacy-profile tscopf`` reproduces the operating point of the GAMS
TSCOPF model of the dataset (Aghahassani et al.): ``Max MW × genfactor``
as the available capacity, wind fixed at 25 % of ``Max MW``, every line
rated 2500 MVA (|I| ≤ 25 p.u. at 1 p.u. voltage), loads at power factor
0.95 and a 0.90–1.05 p.u. voltage band.  With ``--gams`` the bus loads
and shunt capacitors also come from the GAMS data tables.
"""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning
from gtopt_shared.system_builder import demand, element, generator

from pwxlsx2gtopt._gams import GamsData
from pwxlsx2gtopt._reader import PwGen, PwLine, PwWorkbook

logger = logging.getLogger(__name__)

#: ``--operating-point`` choices.
OPERATING_POINTS: tuple[str, ...] = ("opf", "powerworld")

#: Fuel types fixed at ``wind_fraction`` by the tscopf profile.
WIND_FUELS: frozenset[str] = frozenset({"wind"})

#: Slack-unit margin around its Pout injection [MW] (powerworld point).
SLACK_MARGIN_MW = 50.0


@dataclass
class CaseOptions:
    """Conversion options (see the CLI for their meaning)."""

    name: str = "pwcase"
    operating_point: str = "opf"
    s_base: float = 100.0
    slack_bus: int | None = None
    use_genfactor: bool = False
    wind_fraction: float | None = None
    line_rating_mva: float | None = None
    power_factor: float | None = None
    vmin_pu: float | None = None
    vmax_pu: float | None = None
    flat_vset: float | None = None
    ac_check: str | None = None
    scale_objective: float = 1000.0
    demand_fail_cost: float = 1000.0
    gams: GamsData | None = field(default=None, repr=False)


def bus_name(number: int) -> str:
    """gtopt name of PowerWorld bus *number*."""
    return f"b{number}"


def line_name(line: PwLine) -> str:
    """gtopt name of a PowerWorld branch."""
    return f"l{line.from_bus}_{line.to_bus}_{line.circuit}"


def gen_name(gen: PwGen) -> str:
    """gtopt name of a PowerWorld generator."""
    return f"g{gen.bus}_{gen.gen_id}"


def _is_wind(gen: PwGen) -> bool:
    return gen.fuel.strip().lower() in WIND_FUELS


def _bus_kv(book: PwWorkbook) -> dict[int, float]:
    return {b.number: b.nom_kv for b in book.buses}


def _line_items(
    book: PwWorkbook, opts: CaseOptions, keep: set[tuple[int, int, str]] | None
) -> list[dict[str, Any]]:
    """gtopt lines of the closed record branches (*keep*: Pout filter)."""
    kv = _bus_kv(book)
    out: list[dict[str, Any]] = []
    uid = 0
    for ln in book.lines:
        if not ln.closed:
            continue
        key = (min(ln.from_bus, ln.to_bus), max(ln.from_bus, ln.to_bus), ln.circuit)
        if keep is not None and key not in keep:
            logger.warning(
                "line %s is not in the Pout report: dropped from the power-flow case",
                line_name(ln),
            )
            continue
        uid += 1
        volt = kv.get(ln.from_bus) or kv.get(ln.to_bus) or 0.0
        zbase = volt * volt / opts.s_base if volt > 0 else 1.0
        rating = opts.line_rating_mva if opts.line_rating_mva else ln.lim_a
        fields: dict[str, Any] = {
            "bus_a": bus_name(ln.from_bus),
            "bus_b": bus_name(ln.to_bus),
            "reactance": round(ln.x * zbase, 9),
        }
        if volt > 0:
            fields["voltage"] = volt
        if ln.r:
            fields["resistance"] = round(ln.r * zbase, 9)
        if ln.b:
            fields["shunt_q"] = ln.b * opts.s_base
        if rating and rating > 0:
            fields["tmax_ab"] = rating
            fields["tmax_ba"] = rating
            fields["smax"] = rating
        out.append(element("line_array", uid, line_name(ln), **fields))
    return out


def _bus_items(
    book: PwWorkbook, opts: CaseOptions, slack: int, slack_theta: float
) -> list[dict[str, Any]]:
    shunts: dict[str, float] = {}
    if opts.gams is not None:
        shunts = opts.gams.shunts_pu()
    out = []
    for b in sorted(book.buses, key=lambda x: x.number):
        fields: dict[str, Any] = {}
        if b.nom_kv > 0:
            fields["voltage"] = b.nom_kv
        if b.number == slack:
            fields["reference_theta"] = slack_theta
        if opts.vmin_pu is not None:
            fields["vmin_pu"] = opts.vmin_pu
        if opts.vmax_pu is not None:
            fields["vmax_pu"] = opts.vmax_pu
        bsh = shunts.get(str(b.number))
        if bsh:
            fields["shunt_q"] = round(bsh * opts.s_base, 6)
        out.append(element("bus_array", b.number, bus_name(b.number), **fields))
    return out


def _qload(mw: float, mvar: float, opts: CaseOptions) -> float | None:
    if opts.power_factor is not None:
        pf = opts.power_factor
        return round(mw * math.tan(math.acos(pf)), 6) if mw > 0 else None
    return mvar if mvar else None


def _opf_units(
    book: PwWorkbook, opts: CaseOptions
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Generators and the fixed exports of negative-output units."""
    gens: list[dict[str, Any]] = []
    exports: list[dict[str, Any]] = []
    for g in book.gens:
        if not g.closed:
            continue
        if g.gen_mw < 0:
            logger.warning(
                "generator %s (%s) produces %.2f MW in the base case: modelled "
                "as a fixed export demand of %.2f MW",
                gen_name(g),
                g.label or g.area,
                g.gen_mw,
                -g.gen_mw,
            )
            exports.append(
                {"name": f"x{g.bus}_{g.gen_id}", "bus": g.bus, "mw": -g.gen_mw}
            )
            continue
        pmax = g.pmax
        if opts.use_genfactor and g.genfactor is not None:
            pmax = g.pmax * g.genfactor
        pmin = g.pmin
        if opts.wind_fraction is not None and _is_wind(g):
            pmin = pmax = opts.wind_fraction * g.pmax
        if g.cost is None:
            logger.warning("generator %s has no cost: 0 used", gen_name(g))
        fields: dict[str, Any] = {
            "pmin": round(pmin, 6),
            "pmax": round(pmax, 6),
            "capacity": round(pmax, 6),
            "gcost": g.cost if g.cost is not None else 0.0,
        }
        vset = opts.flat_vset if opts.flat_vset is not None else g.vset
        if vset:
            fields["vset"] = vset
        if g.qmin is not None:
            fields["qmin"] = g.qmin
        if g.qmax is not None:
            fields["qmax"] = g.qmax
        gens.append(generator(len(gens) + 1, gen_name(g), bus_name(g.bus), **fields))
    return gens, exports


def _opf_loads(book: PwWorkbook, opts: CaseOptions) -> list[dict[str, Any]]:
    """Loads: the records, or the GAMS ``Pl`` / ``Ql`` tables when given."""
    rows: list[tuple[str, int, float, float]] = []
    gams = opts.gams
    gams_pl = gams.param("Pl") if gams is not None else {}
    if gams is not None and gams_pl:
        ql = gams.param("Ql")
        rec: dict[int, float] = {}
        for ld in book.loads:
            if ld.closed:
                rec[ld.bus] = rec.get(ld.bus, 0.0) + ld.mw
        for key, pl in sorted(gams_pl.items(), key=lambda kv: int(kv[0])):
            mw = pl * opts.s_base
            nb = int(key)
            if abs(mw - rec.get(nb, 0.0)) > 0.05:
                logger.warning(
                    "bus %d: GAMS load %.2f MW, workbook %.2f MW (GAMS used)",
                    nb,
                    mw,
                    rec.get(nb, 0.0),
                )
            if mw > 0:
                rows.append((f"d{nb}", nb, mw, ql.get(key, 0.0) * opts.s_base))
    else:
        for ld in book.loads:
            if ld.closed and ld.mw > 0:
                rows.append((f"d{ld.bus}_{ld.load_id}", ld.bus, ld.mw, ld.mvar))
    out: list[dict[str, Any]] = []
    for uid, (name, bus, mw, mvar) in enumerate(rows, start=1):
        fields: dict[str, Any] = {"lmax": round(mw, 6)}
        if gams_pl and opts.power_factor is None:
            q: float | None = round(mvar, 6) if mvar else None
        else:
            q = _qload(mw, mvar, opts)
        if q:
            fields["qload"] = q
        out.append(demand(uid, name, bus_name(bus), **fields))
    return out


def pout_injections(book: PwWorkbook) -> dict[int, float]:
    """Net injection [MW] of every record bus in the Pout base case.

    Generation minus load minus the flow leaving to buses outside the
    record set (the ties the record set dropped).
    """
    pout = book.require_pout()
    inside = book.bus_numbers()
    inj: dict[int, float] = {}
    for n in sorted(inside):
        pb = pout.get(n)
        if pb is None:
            raise ValueError(f"bus {n} is not in the Pout report")
        out_flow = sum(mw for to, _c, mw in pb.branches if to not in inside)
        inj[n] = pb.gen_mw - pb.load_mw - out_flow
    return inj


def pout_branch_keys(book: PwWorkbook) -> set[tuple[int, int, str]]:
    """``(min bus, max bus, circuit)`` of the Pout branches."""
    keys: set[tuple[int, int, str]] = set()
    for n, pb in (book.pout or {}).items():
        for to, ckt, _mw in pb.branches:
            keys.add((min(n, to), max(n, to), ckt))
    return keys


def _powerworld_units(
    book: PwWorkbook, opts: CaseOptions, slack: int
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Fixed injections of the Pout base case (+ the slack unit)."""
    inj = pout_injections(book)
    gens: list[dict[str, Any]] = []
    loads: list[dict[str, Any]] = []
    vset = opts.flat_vset if opts.flat_vset is not None else 1.0
    for n, p in inj.items():
        if n == slack:
            gens.append(
                generator(
                    len(gens) + 1,
                    f"slack{n}",
                    bus_name(n),
                    pmin=max(0.0, round(p - SLACK_MARGIN_MW, 6)),
                    pmax=round(p + SLACK_MARGIN_MW, 6),
                    capacity=round(p + SLACK_MARGIN_MW, 6),
                    gcost=0.0,
                    vset=vset,
                )
            )
        elif p > 1e-9:
            gens.append(
                generator(
                    len(gens) + 1,
                    f"pf_g{n}",
                    bus_name(n),
                    pmin=round(p, 6),
                    pmax=round(p, 6),
                    capacity=round(p, 6),
                    gcost=0.0,
                    vset=vset,
                )
            )
        elif p < -1e-9:
            loads.append(
                demand(len(loads) + 1, f"pf_d{n}", bus_name(n), lmax=round(-p, 6))
            )
    return gens, loads


def default_slack(book: PwWorkbook, opts: CaseOptions) -> int:
    """The slack bus: ``opts.slack_bus``, else the largest injection."""
    if opts.slack_bus is not None:
        if opts.slack_bus not in book.bus_numbers():
            raise ValueError(f"--slack-bus {opts.slack_bus} is not a record bus")
        return opts.slack_bus
    if opts.operating_point == "powerworld":
        inj = pout_injections(book)
        return max(inj, key=lambda n: (inj[n], -n))
    best = max(
        (g for g in book.gens if g.closed and g.gen_mw >= 0),
        key=lambda g: (g.pmax, -g.bus),
        default=None,
    )
    if best is None:
        return min(book.bus_numbers())
    return best.bus


def build_case(book: PwWorkbook, opts: CaseOptions) -> dict[str, Any]:
    """The gtopt planning dict of *book* under *opts*."""
    if opts.operating_point not in OPERATING_POINTS:
        raise ValueError(f"unknown operating point {opts.operating_point!r}")
    slack = default_slack(book, opts)
    slack_theta = 0.0
    keep = None
    if opts.operating_point == "powerworld":
        gens, loads = _powerworld_units(book, opts, slack)
        slack_theta = round(math.radians(book.require_pout()[slack].va_deg), 9)
        keep = pout_branch_keys(book)
    else:
        gens, exports = _opf_units(book, opts)
        loads = _opf_loads(book, opts)
        for x in exports:
            loads.append(
                demand(
                    len(loads) + 1,
                    x["name"],
                    bus_name(x["bus"]),
                    lmax=round(x["mw"], 6),
                )
            )
    system: dict[str, Any] = {
        "name": opts.name,
        "bus_array": _bus_items(book, opts, slack, slack_theta),
        "generator_array": gens,
        "demand_array": loads,
        "line_array": _line_items(book, opts, keep),
    }
    model: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "line_losses_mode": "none",
        "demand_fail_cost": opts.demand_fail_cost,
        "scale_objective": opts.scale_objective,
    }
    if opts.ac_check:
        model["ac_check"] = opts.ac_check
        model["ac_check_blocks"] = "all"
        model["ac_check_base_mva"] = opts.s_base
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": model,
    }
    simulation = {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    }
    return {"options": options, "simulation": simulation, "system": system}


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
