# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Replication case: coordinated T&D expansion of Moradi-Sepahvand et al.

S. Moradi-Sepahvand, T. Amraee, F. Aminifar, A. Akbari, "Coordinated
expansion planning of transmission and distribution systems integrated
with smart grid technologies", IJEPES 147 (2023) 108859,
doi:10.1016/j.ijepes.2022.108859 (open access, CC BY; arXiv:2310.05776).

IEEE 24-bus RTS (DC power flow) with four IEEE 33-node feeders
(LinDistFlow) at buses 22, 17, 12 and 11; 3 stages of 2 years; 96
representative hours.  The input data are the authors' archive
(``InputTSODSO.rar``: ``24bus.xlsx``, ``33bus.xlsx``,
``All_Data_NL_2019.xlsx``), **downloaded at run time** (licence not
stated, so nothing is committed).  :func:`fetch` needs ``unrar``, ``7z``
or ``bsdtar`` to unpack it.

Cost convention reproduced from the paper (eqs. 1a-1d): every
investment pays its annuity ``CRF(r, LT) x capex`` for both years of
every stage from its build stage to the horizon end, discounted to the
middle of the stage, ``(1+r)^-(2t-1)``; operation is
``2 x 8760 x sum_h rho_h cost_h`` per stage, discounted to its end,
``(1+r)^-2t``.  gtopt discounts both with the stage factor
``(1+r)^-2t``, so the annuities carry an extra ``(1+r)``.  ``r`` = 5 %,
line life 40 yr, wind 20 yr, BES 15 yr (backed out of the paper's
Table II investment totals: 461.5 vs 465.24 M$ lines, 292.7 vs 292.6
M$ BES).

Reduced variant (``--variant reduced``): lines (with rights of way and
the new-bus substation cost), wind plants with the RPS share and the
curtailment cost, thermal units with 3 linear cost segments.  Not
modelled: unit commitment (all ``Pmin = 0`` in the data anyway), ramp
limits and the flexible-ramp reserve, the per-stage curtailment cap
(``beta``), EV taxi charging stations, demand response.  ``--variant
bes`` adds the three battery types.

``python -m opendss2gtopt.bench_tsodso -o DIR [--data DIR] [--variant
reduced|bes] [--coordinated]`` writes ``tsodso.json`` (and, with
``--coordinated``, the feeder cases for the decomposition).
"""

from __future__ import annotations

import argparse
import csv
import heapq
import json
import math
import shutil
import subprocess
import sys
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader
from gtopt_shared.check_options import parse_args_checked
from opendss2gtopt.tsodso_ops import add_paper_operation

ARCHIVE_URL = "https://wp.kntu.ac.ir/amraee/InputTSODSO.rar"
FILES = ("24bus.xlsx", "33bus.xlsx", "All_Data_NL_2019.xlsx")

R = 0.05  # interest and discount rate
LOAD_GROWTH = 0.05  # per year
STAGES = 3
YEARS_PER_STAGE = 2
LT_LINE, LT_WPP, LT_BES, LT_FEEDER, LT_TDG = 40.0, 20.0, 15.0, 40.0, 25.0
LINE_USD_KM = 1.0e6  # IC (data inv_cost = km x 1 M$/km)
ROW_USD_KM = 0.034e6  # right of way Rw
NEW_BUS_USD = 3.358e6  # TSb, substation of a new bus
WPP_USD_MW = 2.0e6
CURTAIL_USD_MWH = 2000.0
RPS_SHARE = 0.20  # alpha: wind capacity >= 20 % of the last-stage peak
BES_USD_MW, BES_USD_MWH, BES_EFF = 0.5e6, 0.05e6, 0.9
WPP_SITES = {3: 180.0, 6: 180.0, 12: 180.0, 14: 180.0, 25: 300.0, 26: 300.0}
NEW_BUSES = (25, 26)
INTERFACE = {"DS1": 22, "DS2": 17, "DS3": 12, "DS4": 11}
SHED_USD_MWH = 10000.0
CIRCUITS = 2  # allowable candidate circuits per corridor
# gtopt's disjunctive DC law for candidate lines (big-M = shortest
# existing-path angle spread); node_angle: with cycle_basis a loop of
# built candidates not linked by existing lines can stay unenforced
KVL_OPTIONS = {"candidate_line_kvl_disjunctive": True, "kirchhoff_mode": "node_angle"}
KVL_MODES = ("builtin", "line-commitment")
BASE_MVA = 100.0
KV_T = 230.0


def crf(life: float, r: float = R) -> float:
    """Capital recovery factor."""
    return r * (1 + r) ** life / ((1 + r) ** life - 1)


def fetch(dest: Path) -> Path:
    """Download and unpack the authors' archive into *dest* (once)."""
    dest.mkdir(parents=True, exist_ok=True)
    if all((dest / f).is_file() for f in FILES):
        return dest
    rar = dest / "InputTSODSO.rar"
    if not rar.is_file():
        with urllib.request.urlopen(ARCHIVE_URL, timeout=120) as resp:  # noqa: S310
            rar.write_bytes(resp.read())
    for tool, args in (
        ("unrar", ["x", "-o+", "-inul", str(rar), str(dest) + "/"]),
        ("7z", ["x", "-y", f"-o{dest}", str(rar)]),
        ("bsdtar", ["-xf", str(rar), "-C", str(dest)]),
    ):
        exe = shutil.which(tool)
        if exe:
            subprocess.run([exe, *args], check=True, capture_output=True)  # noqa: S603
            break
    else:
        raise RuntimeError("no unrar / 7z / bsdtar to unpack the archive")
    missing = [f for f in FILES if not (dest / f).is_file()]
    if missing:
        raise RuntimeError(f"archive lacks {', '.join(missing)}")
    return dest


def _sheets(path: Path) -> dict[str, list[list[Any]]]:
    import openpyxl  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
    return {
        ws.title.strip(): [list(r) for r in ws.iter_rows(values_only=True)]
        for ws in wb.worksheets
    }


def _num(v: Any) -> float | None:
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def _incidence(rows: list[list[Any]]) -> list[tuple[str, str, str]]:
    """(row id, from, to) of an incidence sheet (+1 from, -1 to)."""
    head = [str(h).strip() if h is not None else "" for h in rows[0]]
    out = []
    for r in rows[1:]:
        if r[0] is None or str(r[0]).strip() == "":
            continue
        fr = [head[j] for j, v in enumerate(r[1:], 1) if _num(v) == 1.0]
        to = [head[j] for j, v in enumerate(r[1:], 1) if _num(v) == -1.0]
        if len(fr) == 1 and len(to) == 1:
            out.append((str(r[0]).strip(), fr[0], to[0]))
    return out


def _table(rows: list[list[Any]]) -> dict[str, dict[str, Any]]:
    head = [str(h).strip() if h is not None else "" for h in rows[0]]
    out = {}
    for r in rows[1:]:
        if r[0] is None or str(r[0]).strip() == "":
            continue
        out[str(r[0]).strip()] = {h: v for h, v in zip(head[1:], r[1:]) if h}
    return out


@dataclass
class Data:
    """The parsed archive."""

    t: dict[str, list[list[Any]]]
    d: dict[str, list[list[Any]]]
    hours: list[tuple[float, float, float]] = field(default_factory=list)  # LF,WF,rho

    @classmethod
    def load(cls, root: Path) -> Data:
        """Read the three workbooks."""
        nl = _sheets(root / "All_Data_NL_2019.xlsx")
        rep = next(v for k, v in nl.items() if k.startswith("96"))
        hours = []
        for r in rep[1:]:
            lf, wf, rho = _num(r[1]), _num(r[2]), _num(r[4])
            if lf is not None and wf is not None and rho is not None:
                hours.append((lf, wf, rho))
        return cls(
            t=_sheets(root / "24bus.xlsx"), d=_sheets(root / "33bus.xlsx"), hours=hours
        )


def growth(stage: int) -> float:
    """Demand level of stage *stage* (1-based): ``(1+Lg)^(2t)``."""
    return (1.0 + LOAD_GROWTH) ** (YEARS_PER_STAGE * stage)


def simulation(hours: list[tuple[float, float, float]]) -> dict[str, Any]:
    """3 stages x 96 representative hours; durations = rho x 2 x 8760 h."""
    rho_sum = sum(h[2] for h in hours)
    blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    for t in range(1, STAGES + 1):
        first = len(blocks)
        for _lf, _wf, rho in hours:
            blocks.append(
                {
                    "uid": len(blocks) + 1,
                    "duration": rho / rho_sum * 8760.0 * YEARS_PER_STAGE,
                }
            )
        stages.append(
            {
                "uid": t,
                "name": f"stage{t}",
                "first_block": first,
                "count_block": len(hours),
                "active": 1,
                "chronological": True,
                "discount_factor": (1.0 + R) ** (-YEARS_PER_STAGE * t),
            }
        )
    return {
        "annual_discount_rate": 0.0,
        "block_array": blocks,
        "stage_array": stages,
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    }


def annual(capex: float, life: float) -> float:
    """gtopt ``annual_capcost`` of a capex [USD]: CRF x capex x (1+r)
    (investments discounted to the middle of the stage, eq. 1a)."""
    return crf(life) * capex * (1.0 + R)


def _rows(values: list[float], n_stages: int = STAGES) -> list[list[float]]:
    return [list(values) for _ in range(n_stages)]


def angle_bound(lines: list[dict[str, Any]], a: str, b: str) -> float | None:
    """Largest DC angle spread [rad] between buses *a* and *b*.

    Shortest path over the existing (always in service) lines with edge
    weight ``x_pu x Pmax / S_base`` -- the classic valid big-M of the
    disjunctive candidate-line KVL.  None when no existing path joins
    them (a corridor to a new bus).
    """
    adj: dict[str, list[tuple[str, float]]] = {}
    zbase = KV_T**2 / BASE_MVA
    for ln in lines:
        if "expcap" in ln:
            continue
        w = float(ln["reactance"]) / zbase * float(ln["tmax_ab"]) / BASE_MVA
        adj.setdefault(ln["bus_a"], []).append((ln["bus_b"], w))
        adj.setdefault(ln["bus_b"], []).append((ln["bus_a"], w))
    dist = {a: 0.0}
    heap = [(0.0, a)]
    while heap:
        d, u = heapq.heappop(heap)
        if u == b:
            return d
        if d > dist.get(u, math.inf):
            continue
        for v, w in adj.get(u, []):
            if d + w < dist.get(v, math.inf):
                dist[v] = d + w
                heapq.heappush(heap, (d + w, v))
    return None


def transmission(
    data: Data, *, variant: str, coordinated: bool, kvl: str = "builtin"
) -> dict[str, Any]:
    """The 24(+2)-bus transmission system (gtopt ``system``).

    *kvl* is how a candidate circuit's DC voltage law is relaxed while it
    is unbuilt: ``"builtin"`` (``model_options.candidate_line_kvl_
    disjunctive``, see :data:`KVL_OPTIONS`) or ``"line-commitment"`` (the
    earlier workaround: a LineCommitment big-M whose status a user
    constraint pins to ``capainst / Pmax``; same optimum).
    """
    t = data.t
    lines_data = _table(t["All lines data"])
    loads = _table(t["Load and Generation units data"])
    costs = _table(t["Generators operation Cost"])
    buses = [{"uid": b, "name": f"b{b}", "voltage": KV_T} for b in range(1, 27)]
    buses[12]["reference_theta"] = 0.0  # bus 13 (largest unit)
    lines: list[dict[str, Any]] = []

    switches: list[dict[str, Any]] = []
    links: list[str] = []

    def line(lid: str, a: str, b: str, *, circuit: int = 0) -> None:
        ld = lines_data[lid]
        x_pu = 1.0 / float(ld["BL"])
        km = float(ld["line_length"])
        pmax = float(ld["Pmax"])
        name = f"c{lid}_{a}_{b}_{circuit}" if circuit else f"l{lid}_{a}_{b}"
        el: dict[str, Any] = {
            "uid": len(lines) + 1,
            "name": name,
            "bus_a": f"b{a}",
            "bus_b": f"b{b}",
            "voltage": KV_T,
            "reactance": round(x_pu * KV_T**2 / BASE_MVA, 9),
            "tmax_ab": pmax,
            "tmax_ba": pmax,
        }
        if circuit:
            capex = float(ld["inv_cost"]) * 1e6 + ROW_USD_KM * km
            if int(a) in NEW_BUSES or int(b) in NEW_BUSES:
                capex += NEW_BUS_USD
            el.update(
                {
                    "capacity": 0.0,
                    "expcap": pmax,
                    "expmod": 1,
                    "capmax": pmax,
                    "integer_expmod": True,
                    "annual_capcost": annual(capex, LT_LINE) / pmax,
                }
            )
            del el["tmax_ab"], el["tmax_ba"]
            if kvl == "builtin":
                lines.append(el)
                return
            # Disjunctive DC law: the KVL row of a candidate circuit holds
            # only once it is built (big-M via LineCommitment, status
            # pinned to the built fraction capainst / Pmax).
            sw: dict[str, Any] = {
                "uid": len(switches) + 1,
                "name": f"sw_{name}",
                "line": name,
            }
            dtheta = angle_bound(lines, f"b{a}", f"b{b}")
            if dtheta is not None:  # tight big-M: B x max angle spread
                sw["kvl_big_m"] = round(BASE_MVA / x_pu * dtheta, 6)
            switches.append(sw)
            links.append(
                f"line_commitment('sw_{name}').status - {1.0 / pmax:.10f} * "
                f"line('{name}').capainst = 0"
            )
        lines.append(el)

    for lid, a, b in _incidence(t["A"]):
        line(lid, a, b)
    for lid, a, b in _incidence(t["K"]):
        for circuit in range(1, CIRCUITS + 1):
            line(lid, a, b, circuit=circuit)
    gens: list[dict[str, Any]] = []
    for bus, c in costs.items():
        pmax = float(loads[bus]["Pg_max"])
        for s in ("1", "2", "3"):
            gens.append(
                {
                    "uid": len(gens) + 1,
                    "name": f"g{bus}_s{s}",
                    "bus": f"b{bus}",
                    "pmin": 0.0,
                    "pmax": pmax / 3.0,
                    "gcost": float(c[s]),
                }
            )
    hours = data.hours
    rho = [h[2] for h in hours]
    wf_avg = sum(h[1] * r for h, r in zip(hours, rho)) / sum(rho)
    profiles: list[dict[str, Any]] = []
    wind: list[str] = []
    for wbus, cap in WPP_SITES.items():
        name = f"wpp{wbus}"
        wind.append(name)
        gens.append(
            {
                "uid": len(gens) + 1,
                "name": name,
                "bus": f"b{wbus}",
                "type": "wind",
                "capacity": 0.0,
                "expcap": 1.0,
                "expmod": cap,
                "capmax": cap,
                # curtailment cost 2000 $/MWh of (available - dispatched):
                # -2000 per dispatched MWh plus 2000 x avg wind factor per MW
                "gcost": -CURTAIL_USD_MWH,
                "annual_capcost": annual(WPP_USD_MW, LT_WPP)
                + CURTAIL_USD_MWH * 8760.0 * wf_avg,
            }
        )
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{name}_profile",
                "generator": name,
                "profile": [_rows([h[1] for h in hours])],
            }
        )
    demands: list[dict[str, Any]] = []
    peak_last = 0.0
    lf = [h[0] for h in hours]
    for bus, ld in loads.items():
        pd = _num(ld.get("Pd")) or 0.0
        if pd <= 0.0:
            continue
        if coordinated and int(bus) in INTERFACE.values():
            continue
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": f"d{bus}",
                "bus": f"b{bus}",
                "lmax": [
                    [pd * growth(s) * v for v in lf] for s in range(1, STAGES + 1)
                ],
            }
        )
        peak_last += pd * growth(STAGES)
    if coordinated:
        peak_last += 12.0 * len(INTERFACE) * growth(STAGES)
    # RPS (eq. 3b): installed wind >= alpha x t/T x the stage peak load.
    wind_sum = " + ".join(f"generator('{w}').capainst" for w in wind)
    uc: list[dict[str, Any]] = [
        {
            "uid": t + 1,
            "name": f"rps_t{t + 1}",
            "constraint_type": "raw",
            "expression": f"{wind_sum} >= "
            f"{RPS_SHARE * (t + 1) / STAGES * peak_last / growth(STAGES) * growth(t + 1):.6f}"
            f", for(stage = {t + 1}, block = {(t * len(hours)) + 1})",
        }
        for t in range(STAGES)
    ]
    uc += [
        {
            "uid": len(uc) + k + 1,
            "name": f"kvl_link_{k + 1}",
            "constraint_type": "raw",
            "expression": expr,
        }
        for k, expr in enumerate(links)
    ]
    system: dict[str, Any] = {
        "name": "tsodso_rts24",
        "bus_array": buses,
        "line_array": lines,
        "generator_array": gens,
        "demand_array": demands,
        "generator_profile_array": profiles,
        "user_constraint_array": uc,
    }
    if switches:
        system["line_commitment_array"] = switches
    if variant == "bes":
        system["battery_array"] = batteries(t)
    return system


def batteries(t: dict[str, list[list[Any]]]) -> list[dict[str, Any]]:
    """The three BES types at the candidate buses (integer, one each)."""
    rows = t["BES data"]
    out: list[dict[str, Any]] = []
    for r in rows[1:]:
        if _num(r[0]) is None:
            continue
        bus, typ, pmw, emwh = int(r[0]), int(r[2]), float(r[3]), float(r[4])
        capex = BES_USD_MW * pmw + BES_USD_MWH * emwh
        out.append(
            {
                "uid": len(out) + 1,
                "name": f"bes{bus}_t{typ}",
                "bus": f"b{bus}",
                "input_efficiency": BES_EFF,
                "output_efficiency": BES_EFF,
                "emin": 0.0,
                "emax": emwh,
                "eini": 0.0,
                "capacity": 0.0,
                "expcap": emwh,
                "expmod": 1,
                "integer_expmod": True,
                "pmax_charge": pmw,
                "pmax_discharge": pmw,
                "annual_capcost": annual(capex, LT_BES) / emwh,
                "daily_cycle": False,
            }
        )
    return out


def paper_ops(data: Data, system: dict[str, Any], sim: dict[str, Any]) -> None:
    """Add the paper's ramp, flexible-ramp reserve and curtailment-cap
    constraints (:mod:`opendss2gtopt.tsodso_ops`) to *system*."""
    loads = _table(data.t["Load and Generation units data"])
    costs = _table(data.t["Generators operation Cost"])
    add_paper_operation(
        system,
        sim,
        ramp={f"b{b}": _num(r.get("RampRate")) or 0.0 for b, r in loads.items()},
        pmax={f"b{b}": _num(r.get("Pg_max")) or 0.0 for b, r in loads.items()},
        cost1={f"b{b}": float(c["1"]) for b, c in costs.items()},
        wind_factor=[h[1] for h in data.hours],
    )


def planning(
    data: Data, *, variant: str = "reduced", kvl: str = "builtin", ops: bool = False
) -> dict[str, Any]:
    """The uncoordinated (transmission-only, Table II) planning.

    *ops* adds the paper's ramp / flexible-ramp reserve / curtailment-cap
    constraints and the BES mode exclusivity (:func:`paper_ops`)."""
    mo: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "demand_fail_cost": SHED_USD_MWH,
        "scale_objective": 1000,
    }
    if kvl == "builtin":
        mo.update(KVL_OPTIONS)
    sim = simulation(data.hours)
    system = transmission(data, variant=variant, coordinated=False, kvl=kvl)
    if ops:
        paper_ops(data, system, sim)
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": mo,
        },
        "simulation": sim,
        "system": system,
    }


FEEDER_KV = 12.66
FEEDER_ZBASE = FEEDER_KV**2 / BASE_MVA  # BL, GL are 1/x, 1/r in pu of 100 MVA
DS_PEAK_MW = 3.715  # IEEE 33-node peak (Node data Pd are shares of it)
SUB_MW = 4.0  # Node data d1 Pg_max / Qg_max: the substation import
TDG_MW = 3.0
DS_Q_RATIO = 2300.0 / 3715.0  # Q/P of IEEE 33-node (MATPOWER case33bw)
FEEDER_USD_KM = 0.02e6 + 0.007e6  # IF + DR
NEW_NODE_USD = 0.95e6  # DSb
TDG_USD = 0.98e6  # DT, one 3 MW unit
WDG_USD_MW = 0.65e6  # DW
LT_WDG = 20.0
WDG_SITES = {"d16": 0.5, "d22": 1.0, "d30": 1.0, "d34": 2.5, "d35": 2.5}
V_BAND = (0.90, 1.10)  # assumption (not stated in the paper)


def feeder(data: Data, tag: str, *, price: float) -> dict[str, Any]:
    """One IEEE 33-node distribution system as a gtopt planning.

    LinDistFlow, head ``d1`` (the interface bus) first with a ``source``
    import generator (the head equivalent of the decomposition attaches
    there).  Existing feeders: the 37 of the data (the radial tree and
    the five ties, closed -- the LinDistFlow rows of the paper's eq. 12
    hold on every feeder, no loop-angle rows); candidate feeders; TDG (3
    MW, 3 cost segments) and WDG candidates.  The substation import
    (``d1`` Pg_max 4 MW) is the head link rating.
    """
    d = data.d
    fdata = _table(d["All Feeders data"])
    nodes = _table(d["Node data"])
    tdg_cost = _table(d["Operation cost of TDG"])
    names = list(nodes)  # d1..d35
    buses = [
        {
            "uid": i + 1,
            "name": n,
            "voltage": FEEDER_KV,
            "vmin_pu": V_BAND[0],
            "vmax_pu": V_BAND[1],
        }
        for i, n in enumerate(names)
    ]
    buses[0].pop("vmin_pu")
    buses[0].pop("vmax_pu")
    buses[0]["reference_theta"] = 0.0
    buses[0]["reference_voltage"] = 1.0
    existing = _incidence(d["Ad"])  # 32 radial branches + the 5 ties (closed)
    lines: list[dict[str, Any]] = []

    def ohms(fid: str) -> tuple[float, float]:
        f = fdata[fid]
        return FEEDER_ZBASE / float(f["GL"]), FEEDER_ZBASE / float(f["BL"])

    for fid, a, b in existing:
        r_ohm, x_ohm = ohms(fid)
        lines.append(
            {
                "uid": len(lines) + 1,
                "name": f"f{fid}",
                "bus_a": a,
                "bus_b": b,
                "voltage": FEEDER_KV,
                "resistance": r_ohm,
                "reactance": x_ohm,
                "tmax_ab": float(fdata[fid]["Pmax"]),
                "tmax_ba": float(fdata[fid]["Pmax"]),
            }
        )
    new_nodes = {"d34", "d35"}
    for fid, a, b in _incidence(d["Kd"]):
        f = fdata[fid]
        r_ohm, x_ohm = ohms(fid)
        km = float(f["line_length"])
        capex = FEEDER_USD_KM * km + (
            NEW_NODE_USD if a in new_nodes or b in new_nodes else 0.0
        )
        pmax = float(f["Pmax"])
        lines.append(
            {
                "uid": len(lines) + 1,
                "name": f"c{fid}",
                "bus_a": a,
                "bus_b": b,
                "voltage": FEEDER_KV,
                "resistance": r_ohm,
                "reactance": x_ohm,
                "capacity": 0.0,
                "expcap": pmax,
                "expmod": 1,
                "capmax": pmax,
                "integer_expmod": True,
                "annual_capcost": annual(capex, LT_FEEDER) / pmax,
            }
        )
    lf = [h[0] for h in data.hours]
    wf = [h[1] for h in data.hours]
    demands: list[dict[str, Any]] = []
    for n, nd in nodes.items():
        share = _num(nd.get("Pd")) or 0.0
        if share <= 0.0:
            continue
        q_share = _num(nd.get("qd")) or 0.0
        pf = None
        p_mw, q_mw = share * DS_PEAK_MW, q_share * DS_PEAK_MW * DS_Q_RATIO
        if q_mw > 0.0:
            pf = round(p_mw / math.hypot(p_mw, q_mw), 6)
        dem: dict[str, Any] = {
            "uid": len(demands) + 1,
            "name": f"{n}_load",
            "bus": n,
            "lmax": [[p_mw * growth(t) * v for v in lf] for t in range(1, STAGES + 1)],
        }
        if pf is not None:
            dem["power_factor"] = pf
        demands.append(dem)
    gens: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "source",
            "bus": names[0],
            "pmin": 0.0,
            "pmax": SUB_MW,
            "qmin": -SUB_MW,
            "qmax": SUB_MW,
            "gcost": price,
            "type": "import",
        }
    ]
    for n, c in tdg_cost.items():
        # one 3 MW unit, 3 equal segments at increasing cost (fuel price 1)
        gens.append(
            {
                "uid": len(gens) + 1,
                "name": f"tdg_{n}",
                "bus": n,
                "pmin": 0.0,
                "qmin": -TDG_MW,
                "qmax": TDG_MW,
                "fuel": "unit_cost",
                "pmax_segments": [TDG_MW / 3, 2 * TDG_MW / 3, TDG_MW],
                "heat_rate_segments": [float(c[k]) for k in ("1", "2", "3")],
                "capacity": 0.0,
                "expcap": TDG_MW,
                "expmod": 1,
                "capmax": TDG_MW,
                "integer_expmod": True,
                "annual_capcost": annual(TDG_USD, LT_TDG) / TDG_MW,
            }
        )
    profiles: list[dict[str, Any]] = []
    wf_avg = sum(w * h[2] for w, h in zip(wf, data.hours)) / sum(
        h[2] for h in data.hours
    )
    for n, cap in WDG_SITES.items():
        gname = f"wdg_{n}"
        capex = WDG_USD_MW
        gens.append(
            {
                "uid": len(gens) + 1,
                "name": gname,
                "bus": n,
                "type": "wind",
                "capacity": 0.0,
                "expcap": 1.0,
                "expmod": cap,
                "capmax": cap,
                "gcost": -CURTAIL_USD_MWH,
                "annual_capcost": annual(capex, LT_WDG)
                + CURTAIL_USD_MWH * 8760.0 * wf_avg,
            }
        )
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{gname}_profile",
                "generator": gname,
                "profile": [_rows(wf)],
            }
        )
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "network_model": "lindistflow",
                # the 5 closed ties mesh the system: loop (angle) rows
                "ldf_loop_rows": "auto",
                "demand_fail_cost": SHED_USD_MWH,
                "scale_objective": 1000,
            },
        },
        "simulation": simulation(data.hours),
        "system": {
            "name": tag,
            "bus_array": buses,
            "line_array": lines,
            "generator_array": gens,
            "demand_array": demands,
            "generator_profile_array": profiles,
            "fuel_array": [{"uid": 1, "name": "unit_cost", "price": 1.0}],
        },
    }


def coordinated(
    data: Data,
    *,
    variant: str = "reduced",
    price: float = 25.0,
    feeder_model: str = "lindistflow",
    kvl: str = "builtin",
    signed_head: bool = False,
) -> tuple[Any, list[Any]]:
    """The T&D split: transmission upstream (DC) + 4 feeder cases.

    *signed_head* lets a feeder export to transmission (the substation
    window becomes ``[-4, 4]`` MW and the Benders head flow is signed);
    off, the substation imports only (``tmax_ba = 0``).

    *feeder_model* ``"dc"`` puts the feeders on the DC power flow too, so
    one monolithic gtopt case can hold the whole T&D system (gtopt has a
    single ``network_model`` per case) -- the exactness check of the
    decomposition; ``"lindistflow"`` is the paper's distribution model.
    """
    # pylint: disable=import-outside-toplevel
    from .vad_decomp import DecompOptions, UpstreamNet, attach_head

    opt = DecompOptions(
        head_pu=1.0, energy_price=price, mv_kv=None, signed_head=signed_head
    )
    system = transmission(data, variant=variant, coordinated=True, kvl=kvl)
    kvl_mo = dict(KVL_OPTIONS) if kvl == "builtin" else None
    net = UpstreamNet(
        system=system,
        attach={tag: f"b{bus}" for tag, bus in INTERFACE.items()},
        default_bus=f"b{INTERFACE['DS1']}",
        model="kirchhoff",
        fix_head_voltage=False,
        model_options=kvl_mo,
    )
    cases = []
    for tag in INTERFACE:
        pl = feeder(data, tag, price=price)
        if feeder_model != "lindistflow":
            # lossless DC like the transmission: with resistances the DC
            # loss rows would let negative LMPs (wind at -Cwc) burn
            # energy in the feeders, a channel LinDistFlow does not have
            pl["options"]["model_options"]["network_model"] = feeder_model
            pl["options"]["model_options"].pop("ldf_loop_rows", None)
            if kvl_mo:  # the feeders' candidate circuits are DC lines too
                pl["options"]["model_options"].update(kvl_mo)
            for ln in pl["system"]["line_array"]:
                ln.pop("resistance", None)
        fc = attach_head(tag, pl, opt)
        link = next(
            ln for ln in pl["system"]["line_array"] if int(ln["uid"]) == fc.link_uid
        )
        # substation import 0..4 MW (Node data d1: Pg_min 0, Pg_max 4):
        # no export to transmission, as the head equivalent (P >= 0)
        link["tmax_ab"] = SUB_MW
        link["tmax_ba"] = SUB_MW if signed_head else 0.0
        cases.append(fc)
    return (opt, net), cases


def _stage_values(out: Path, cls: str, uid: int) -> list[float]:
    """capainst per stage (1..STAGES) of element *uid* (0 when absent)."""
    vals = [0.0] * STAGES
    df = output_reader.read_stream_pandas(out, f"{cls}/capainst_sol", uid=uid)
    if df is None:
        return vals
    for stage, value in zip(df["stage"], df["value"], strict=True):
        vals[int(stage) - 1] = float(value)
    return vals


def summarize(pl: dict[str, Any], out: Path, obj: float) -> dict[str, Any]:
    """Paper-style totals [M$] and the built plan per stage.

    Investment = the annuities of the built capacity (gtopt's own
    capacity cost, which reproduces eq. 1a); operation = the rest of the
    objective (thermal energy + wind curtailment, eq. 1c).
    """
    disc = [st["discount_factor"] for st in pl["simulation"]["stage_array"]]
    hours = 8760.0 * YEARS_PER_STAGE
    inv: dict[str, float] = {}
    plan: dict[str, list[str]] = {f"stage{t + 1}": [] for t in range(STAGES)}
    system = pl["system"]
    for cls, arr, kind in (
        ("Line", "line_array", "line"),
        ("Generator", "generator_array", "wpp"),
        ("Battery", "battery_array", "bes"),
    ):
        for el in system.get(arr, []):
            if "expcap" not in el:
                continue
            cap = _stage_values(out, cls, int(el["uid"]))
            ann = float(el["annual_capcost"])
            if kind == "wpp":
                ann = annual(WPP_USD_MW, LT_WPP)
            inv[kind] = inv.get(kind, 0.0) + sum(
                c * ann * hours / 8760.0 * d for c, d in zip(cap, disc)
            )
            prev = 0.0
            for t, c in enumerate(cap):
                if c > prev + 1e-6:
                    unit = float(el["expcap"])
                    n = (c - prev) / unit
                    tag = (
                        el["name"]
                        if kind != "wpp"
                        else f"{el['name']}:{c - prev:.1f}MW"
                    )
                    plan[f"stage{t + 1}"].append(
                        tag if kind == "wpp" or abs(n - 1) < 1e-6 else f"{n:.2f}x{tag}"
                    )
                prev = max(prev, c)
    total_inv = sum(inv.values())
    return {
        "objective_musd": obj / 1e6,
        "investment_musd": {k: v / 1e6 for k, v in inv.items()},
        "ttic_musd": total_inv / 1e6,
        "ttoc_musd": (obj - total_inv) / 1e6,
        "plan": plan,
    }


def _run_coordinated(args: argparse.Namespace, data: Data) -> int:
    # pylint: disable=import-outside-toplevel
    from dataclasses import asdict

    from .vad_decomp import build_upstream, set_priced
    from .vad_decomp_run import GtoptRunner, format_table, run_study

    (opt, net), cases = coordinated(
        data,
        variant=args.variant,
        feeder_model=args.feeder_model,
        kvl=args.candidate_kvl,
        signed_head=args.signed_head,
    )
    for fc in cases:
        (args.output / f"feeder_{fc.tag}.json").write_text(
            json.dumps(set_priced(fc, opt.price()), indent=1) + "\n", encoding="utf-8"
        )
    (args.output / "upstream.json").write_text(
        json.dumps(build_upstream(opt, cases[0].planning, [], net=net), indent=1)
        + "\n",
        encoding="utf-8",
    )
    if args.gtopt is None:
        print(f"wrote {len(cases)} feeder cases and upstream.json to {args.output}")
        return 0
    runner = GtoptRunner(
        binary=args.gtopt,
        workdir=args.output / "work",
        solver=args.solver,
        threads=args.threads,
    )
    methods = [m for m in args.methods.split(",") if m]
    res = run_study(
        cases,
        opt,
        runner,
        methods=methods,
        mip=not args.lp,
        max_iter=args.max_iter,
        jobs=args.jobs,
        price_iters=1,
        net=net,
    )
    print(format_table(res))
    (args.output / "results.json").write_text(
        json.dumps([asdict(r) for r in res], indent=1) + "\n", encoding="utf-8"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """CLI: write the replication case(s)."""
    p = argparse.ArgumentParser(prog="opendss2gtopt-bench-tsodso")
    p.add_argument("-o", "--output", type=Path, required=True)
    p.add_argument(
        "--data",
        type=Path,
        default=None,
        help="unpacked archive dir (default: download into OUTPUT/data)",
    )
    p.add_argument("--variant", choices=("reduced", "bes"), default="reduced")
    p.add_argument(
        "--candidate-kvl",
        choices=KVL_MODES,
        default="builtin",
        help="voltage law of unbuilt candidate circuits: gtopt's "
        "candidate_line_kvl_disjunctive (default) or the LineCommitment "
        "workaround",
    )
    p.add_argument(
        "--coordinated",
        action="store_true",
        help="T&D study: transmission + 4 feeders, decomposed",
    )
    p.add_argument(
        "--feeder-model", choices=("lindistflow", "dc"), default="lindistflow"
    )
    p.add_argument("--gtopt", default=None, help="solve with this gtopt binary")
    p.add_argument("--solver", default="highs")
    p.add_argument("--threads", type=int, default=2)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--methods", default="two-pass,benders")
    p.add_argument("--max-iter", type=int, default=20)
    p.add_argument("--lp", action="store_true", help="LP relaxation study")
    p.add_argument(
        "--signed-head",
        action="store_true",
        help="coordinated study: feeders may export to transmission "
        "(substation window [-4, 4] MW instead of [0, 4] MW)",
    )
    p.add_argument(
        "--paper-ops",
        action="store_true",
        help="add the paper's ramp limits, flexible-ramp reserve, wind "
        "curtailment cap and BES mode exclusivity (uncoordinated case)",
    )
    p.add_argument(
        "--summarize",
        type=Path,
        default=None,
        help="gtopt output dir of the written case: print the totals",
    )
    args = parse_args_checked(p, argv)
    root = args.data or fetch(args.output / "data")
    data = Data.load(root)
    args.output.mkdir(parents=True, exist_ok=True)
    if args.coordinated:
        return _run_coordinated(args, data)
    pl = planning(
        data, variant=args.variant, kvl=args.candidate_kvl, ops=args.paper_ops
    )
    out = args.output / f"tsodso_{args.variant}.json"
    out.write_text(json.dumps(pl, indent=1) + "\n", encoding="utf-8")
    if args.summarize is not None:
        with (args.summarize / "solution.csv").open(newline="", encoding="utf-8") as fh:
            obj = float(next(csv.DictReader(fh))["obj_value"])
        print(json.dumps(summarize(pl, args.summarize, obj), indent=1))
        return 0
    print(
        f"wrote {out}: {len(pl['system']['line_array'])} lines, "
        f"{len(data.hours)} hours x {STAGES} stages"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
