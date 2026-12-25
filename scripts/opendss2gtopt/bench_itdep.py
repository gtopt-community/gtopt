# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validation case: integrated T&D expansion, 36-node system.

G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, A. Sánchez de la Nieta,
M. Gibescu, "Integrated transmission and distribution system expansion
planning under uncertainty", IEEE Trans. Smart Grid 12(5) (2021)
4113-4125, doi:10.1109/TSG.2021.3071385 (Table II, Fig. 1).

The 36-node system is a Garver-based 6-node transmission system (DC
power flow, 8 candidate circuits, a 250 MVA wind candidate at node 1)
with two 15-node distribution systems (linearised AC: LinDistFlow
without losses) at interface nodes 4 and 5: 16 fixed and 10
replaceable feeders, 10 replacement alternatives (11.7 -> 23.4 MVA)
and 10 new feeders to 4 new nodes, radial.  Static target year, 3
demand-growth scenarios x 4 seasons x 35 operating conditions = 420
operating conditions, annualised investment costs, an annual
investment budget.

The data are the electronic companion of N.-U.-R. Chowdhury, G.
Muñoz-Delgado, N. Alguacil, J. Contreras, "Privacy-preserving
coordinated expansion planning of transmission and distribution
systems", Zenodo doi:10.5281/zenodo.16452440 (CC BY 4.0), downloaded at
run time.  Its 36-node workbook carries the same system (the annual
costs per MVA reproduce Table II of the 2021 paper).

Mapping to gtopt (``model_options``):

* mixed per-zone network: transmission buses DC (``node_angle`` KVL,
  ``candidate_line_kvl_disjunctive``), distribution buses LinDistFlow,
  the interface feeders boundary branches with w = 1 at the
  transmission end and Q free (``ldf_boundary_q = free``), eq. (42);
* impedances in p.u. on 100 MVA: 100 kV transmission, 10 kV distribution
  (x_Ω = x_pu · V²/100);
* box limits |P|, |Q| <= S of eqs. (27)-(38): ``mva_polygon_sides = 4``;
* replacement alternatives: ``Line.replaces``;
* radiality (40): ``ldf_radiality`` (spanning forest; it forces the
  new nodes to be connected, which (40) leaves to the costs);
* budget (10): one raw user constraint on the capacities;
* the 3 long-term scenarios are blocks of duration π_ω Δ_bs (static,
  no coupling between operating conditions, so the objective is the
  same as with scenarios).

``python -m opendss2gtopt.bench_itdep -o DIR [--dg] [--conditions K]
[--growth-scenarios 1,2,3]`` writes ``itdep36.json``;
``--summarize OUT`` prints Table II's cost split of a gtopt run.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader
from gtopt_shared.download import download_to, offline, user_cache_dir
from gtopt_shared.safe_archive import check_zip
from gtopt_shared.check_options import parse_args_checked

DATA_URL = (
    "https://zenodo.org/api/records/16452440/files/"
    "01.%2036%20Node%20Test%20System%20Input%20Data.xlsx/content"
)
DATA_FILE = "01. 36 Node Test System Input Data.xlsx"
DATA_SHA256 = "c73ab71a48ecdd6d53f14f3ab67b96583d674713041a3035a43bbe40769103c3"

BASE_MVA = 100.0
KV_T = 100.0  # transmission: x_Ω = x_pu
KV_D = 10.0  # distribution: r_Ω = r_pu·V²/BASE = r_pu / 1
V_BAND = (0.95, 1.05)  # distribution voltage limits [p.u.]
BUDGET = 25.0e6  # annual investment budget, eq. (10) [$]
INTERFACE = (4, 5)

#: Table II of the paper (10^6 $): (transmission, distribution) per item.
PAPER_TABLE_II: dict[str, dict[str, tuple[float, float]]] = {
    "no_dg": {
        "generation_investment": (22.620, 0.000),
        "network_investment": (2.317, 0.063),
        "production": (71.576, 0.000),
        "load_shedding": (0.000, 6.682),
        "total": (96.513, 6.745),
    },
    "dg": {
        "generation_investment": (10.214, 13.182),
        "network_investment": (1.545, 0.059),
        "production": (65.691, 3.794),
        "load_shedding": (0.362, 0.687),
        "total": (77.812, 17.722),
    },
}
PAPER_TOTAL = {"no_dg": 103.258, "dg": 95.534}
#: Fig. 1(b): transmission circuits built without DG.
PAPER_PLAN_NO_DG_T = ("1-5", "2-3", "2-6", "3-5", "4-6")


def fetch(dest: Path | None = None) -> Path:
    """Path of the 36-node workbook (downloaded once, SHA-256 checked)."""
    folder = dest or user_cache_dir("bench_itdep", "GTOPT_BENCH_ITDEP_DATA")
    path = folder / DATA_FILE
    if not path.is_file():
        if offline():
            raise RuntimeError(f"{path} missing and GTOPT_OFFLINE is set")
        download_to(DATA_URL, path, timeout=120)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != DATA_SHA256:
        raise RuntimeError(f"{path}: SHA-256 {digest} != {DATA_SHA256}")
    return path


def _num(v: Any) -> float | None:
    if v is None or isinstance(v, bool):
        return None
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def _sheets(path: Path) -> dict[str, list[list[Any]]]:
    import openpyxl  # pylint: disable=import-outside-toplevel

    with zipfile.ZipFile(path) as zf:
        check_zip(zf)
    wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
    return {
        ws.title.strip(): [list(r) for r in ws.iter_rows(values_only=True)]
        for ws in wb.worksheets
    }


def _block(rows: list[list[Any]], col: int, width: int) -> list[list[float]]:
    """Numeric rows of the column group ``[col, col + width)``."""
    out: list[list[float]] = []
    for r in rows:
        cells = [_num(r[j]) if j < len(r) else None for j in range(col, col + width)]
        if cells and all(c is not None for c in cells):
            out.append([float(c) for c in cells if c is not None])
    return out


@dataclass
class Data:  # pylint: disable=too-many-instance-attributes
    """The 36-node workbook, parsed."""

    demand_t: list[tuple[int, float, float]] = field(default_factory=list)
    demand_d: list[tuple[int, float, float, float]] = field(default_factory=list)
    gen_t: list[tuple[int, float, float]] = field(default_factory=list)
    gen_d: list[tuple[int, float, float]] = field(default_factory=list)
    wind_t: list[tuple[int, float, float]] = field(default_factory=list)
    wind_d: list[tuple[int, float, float]] = field(default_factory=list)
    line_t: list[tuple[int, int, float, float]] = field(default_factory=list)
    fixed_d: list[tuple[int, int, float, float, float]] = field(default_factory=list)
    repl_d: list[tuple[int, int, float, float, float]] = field(default_factory=list)
    cand_t: list[tuple[int, int, float, float, float]] = field(default_factory=list)
    alt_d: list[tuple[int, int, float, float, float, float]] = field(
        default_factory=list
    )
    new_d: list[tuple[int, int, float, float, float, float]] = field(
        default_factory=list
    )
    growth: list[float] = field(default_factory=list)
    prob: list[float] = field(default_factory=list)
    #: (season, condition) -> hours, demand factors, wind factors (nodes 1-6)
    hours: dict[tuple[int, int], float] = field(default_factory=dict)
    load_f: dict[tuple[int, int], list[float]] = field(default_factory=dict)
    wind_f: dict[tuple[int, int], list[float]] = field(default_factory=dict)


def parse(path: Path) -> Data:
    """Read the workbook's sheets (column groups as laid out by the authors)."""
    s = _sheets(path)
    d = Data()
    dem = s["Demands"]
    d.demand_t = [(int(n), pd, c) for _, n, pd, c in _block(dem, 0, 4) if pd > 0]
    d.demand_d = [(int(n), pd, c, pf) for _, n, pd, c, pf in _block(dem, 5, 5)]
    eg = s["Existing generation"]
    d.gen_t = [(int(n), cap, c) for _, n, cap, c in _block(eg, 0, 4)]
    d.gen_d = [(int(n), cap, c) for _, n, cap, c in _block(eg, 5, 4)]
    cg = s["Candidate generation"]
    el = s["Existing lines"]
    cl = s["Candidate lines"]
    d.line_t = [(int(a), int(b), c, x) for _, a, b, c, x in _block(el, 0, 5)]
    d.cand_t = [(int(a), int(b), c, x, ic) for _, a, b, c, x, ic in _block(cl, 0, 6)]
    if _is_dataport_layout(cg):
        _parse_dataport_lines(d, cg, el, cl)
    else:
        d.wind_t = [(int(n), cap, ic) for _, n, cap, ic, _, _ in _block(cg, 0, 6)]
        d.wind_d = [(int(n), cap, ic) for _, n, cap, ic, _, _ in _block(cg, 7, 6)]
        d.fixed_d = [(int(a), int(b), c, r, x) for _, a, b, c, r, x in _block(el, 6, 6)]
        d.repl_d = [(int(a), int(b), c, r, x) for _, a, b, c, r, x in _block(el, 13, 6)]
        d.alt_d = [
            (int(a), int(b), c, r, x, ic) for _, a, b, c, r, x, ic in _block(cl, 7, 7)
        ]
        d.new_d = [
            (int(a), int(b), c, r, x, ic) for _, a, b, c, r, x, ic in _block(cl, 15, 7)
        ]
    d.growth = [g for _, g in _block(s["LTU_Demand growth factors"], 0, 2)]
    d.prob = [p for _, p in _block(s["LTU_Probabilities"], 0, 2)]
    for b, k, h in _block(s["STU_Number of hours"], 0, 3):
        d.hours[(int(b), int(k))] = h
    n_t = len(transmission_nodes(d))
    for sheet, dest in (
        ("STU_Nodal Demand Factors", d.load_f),
        ("STU_Nodal Wind Power Factors", d.wind_f),
    ):
        for row in _block(s[sheet], 0, 2 + n_t):
            dest[(int(row[0]), int(row[1]))] = row[2:]
    if not d.hours or set(d.hours) != set(d.load_f) or set(d.hours) != set(d.wind_f):
        raise RuntimeError(f"{path}: hours and factors of different conditions")
    if not d.growth or len(d.growth) != len(d.prob):
        raise RuntimeError(f"{path}: growth factors and probabilities differ")
    return d


def _is_dataport_layout(cand_gen: list[list[Any]]) -> bool:
    """True for the IEEE DataPort layout (doi:10.21227/fszc-vp11): the
    candidate-generation groups have no total-cost column, so the
    distribution group starts at column 6 (column 7 in the Zenodo
    companion)."""
    head = cand_gen[0] if cand_gen else []
    return len(head) > 6 and head[6] is not None


def _parallel(r1: float, r2: float) -> float:
    return r1 * r2 / (r1 + r2)


def _parse_dataport_lines(
    d: Data,
    cand_gen: list[list[Any]],
    existing: list[list[Any]],
    candidates: list[list[Any]],
) -> None:
    """The DataPort workbooks list every existing feeder in one group
    and every candidate feeder in another.  A candidate on an existing
    corridor is a second circuit in parallel: it is mapped to the
    replacement alternative it is equivalent to (ratings added,
    impedances in parallel; exact for the LinDistFlow drop when the
    circuits share the r/x ratio, as all of them do), the others are new
    feeders.  This is the form of the Zenodo companion of the 36-node
    system."""
    d.wind_t = [(int(n), cap, ic) for _, n, cap, ic, _ in _block(cand_gen, 0, 5)]
    d.wind_d = [(int(n), cap, ic) for _, n, cap, ic, _ in _block(cand_gen, 6, 5)]
    lines = {(int(a), int(b)): (c, r, x) for _, a, b, c, r, x in _block(existing, 6, 6)}
    reinforced: set[tuple[int, int]] = set()
    for _, a, b, c, r, x, ic in _block(candidates, 7, 7):
        key = (int(a), int(b))
        if key in lines:
            c0, r0, x0 = lines[key]
            d.alt_d.append(
                (key[0], key[1], c0 + c, _parallel(r0, r), _parallel(x0, x), ic)
            )
            reinforced.add(key)
        else:
            d.new_d.append((key[0], key[1], c, r, x, ic))
    for key, (c, r, x) in lines.items():
        dest = d.repl_d if key in reinforced else d.fixed_d
        dest.append((key[0], key[1], c, r, x))


def conditions(
    data: Data, per_season: int | None = None
) -> list[tuple[int, int, float]]:
    """(season, condition, hours) kept: all, or the *per_season* longest
    conditions of each season with the season's hours rescaled."""
    keep: list[tuple[int, int, float]] = []
    for b in sorted({k[0] for k in data.hours}):
        conds = sorted(k for k in data.hours if k[0] == b)
        if per_season:
            conds = sorted(conds, key=lambda k: (-data.hours[k], k))[:per_season]
            conds.sort()
        total = sum(data.hours[k] for k in data.hours if k[0] == b)
        kept = sum(data.hours[k] for k in conds)
        keep += [(b, k[1], data.hours[k] * total / kept) for k in conds]
    return keep


def _unique(name: str, used: set[str]) -> str:
    """*name*, or ``name_<k>`` for the k-th unit at the same node or
    circuit on the same corridor (the 334-node system has several)."""
    out, k = name, 1
    while out in used:
        k += 1
        out = f"{name}_{k}"
    used.add(out)
    return out


def _node_bus(n: int) -> str:
    return f"n{n}"


def interfaces(data: Data) -> dict[int, int]:
    """Transmission node of every node: itself, or for a distribution
    node the interface node its feeders reach (it follows that node's
    demand and wind profiles, as in the paper)."""
    t_nodes = transmission_nodes(data)
    adj: dict[int, set[int]] = {}
    for a, b, *_ in data.fixed_d + data.repl_d + data.new_d:
        adj.setdefault(a, set()).add(b)
        adj.setdefault(b, set()).add(a)
    out = {n: n for n in t_nodes}
    for root in t_nodes:
        stack = [root]
        while stack:
            for m in adj.get(stack.pop(), ()):
                if m not in out:
                    out[m] = root
                    stack.append(m)
    return out


def transmission_nodes(data: Data) -> list[int]:
    """Nodes of the transmission lines, candidates, units and loads."""
    return sorted(
        {n for ln in data.line_t + data.cand_t for n in ln[:2]}
        | {n for n, *_ in data.gen_t + data.wind_t + data.demand_t}
    )


def build(  # pylint: disable=too-many-locals,too-many-statements
    data: Data,
    *,
    dg: bool = False,
    dg_q: str = "zero",
    per_season: int | None = None,
    growth_scenarios: tuple[int, ...] | None = None,
    budget: float | None = BUDGET,
    radiality: bool = True,
) -> dict[str, Any]:
    """The gtopt planning (one stage, one block per operating condition)."""
    omegas = growth_scenarios or tuple(range(1, len(data.growth) + 1))
    p_sum = sum(data.prob[w - 1] for w in omegas)
    conds = conditions(data, per_season)
    blocks: list[dict[str, Any]] = []
    load_mult: list[float] = []  # growth x per block
    keys: list[tuple[int, int]] = []
    for w in omegas:
        for b, k, h in conds:
            blocks.append(
                {"uid": len(blocks) + 1, "duration": data.prob[w - 1] / p_sum * h}
            )
            load_mult.append(data.growth[w - 1])
            keys.append((b, k))

    iface = interfaces(data)
    col = {n: i for i, n in enumerate(transmission_nodes(data))}

    def lf(n: int) -> list[float]:
        i = col[iface[n]]
        return [g * data.load_f[key][i] for g, key in zip(load_mult, keys)]

    def wf(n: int) -> list[float]:
        i = col[iface[n]]
        return [data.wind_f[key][i] for key in keys]

    t_nodes = transmission_nodes(data)
    d_nodes = sorted(
        {n for ln in data.fixed_d + data.repl_d + data.new_d for n in ln[:2]}
        - set(t_nodes)
    )
    buses: list[dict[str, Any]] = [
        {"uid": n, "name": _node_bus(n), "voltage": KV_T} for n in t_nodes
    ]
    buses[0]["reference_theta"] = 0.0
    buses += [
        {
            "uid": n,
            "name": _node_bus(n),
            "voltage": KV_D,
            "vmin_pu": V_BAND[0],
            "vmax_pu": V_BAND[1],
        }
        for n in d_nodes
    ]
    lines: list[dict[str, Any]] = []
    budget_terms: list[str] = []

    def add_line(  # pylint: disable=too-many-arguments
        name: str,
        a: int,
        b: int,
        cap: float,
        x_pu: float,
        *,
        r_pu: float | None = None,
        cost: float | None = None,
        replaces: str | None = None,
    ) -> None:
        kv = KV_D if r_pu is not None else KV_T
        zb = kv**2 / BASE_MVA
        el: dict[str, Any] = {
            "uid": len(lines) + 1,
            "name": name,
            "bus_a": _node_bus(a),
            "bus_b": _node_bus(b),
            "voltage": kv,
            "reactance": round(x_pu * zb, 10),
        }
        if r_pu is not None:
            el["resistance"] = round(r_pu * zb, 10)
        if cost is None:
            el["tmax_ab"] = cap
            el["tmax_ba"] = cap
        else:
            el.update(
                {
                    "type": "candidate",
                    "capacity": 0.0,
                    "expcap": cap,
                    "expmod": 1,
                    "capmax": cap,
                    "integer_expmod": True,
                    "annual_capcost": cost / cap,
                }
            )
            budget_terms.append(f"{cost / cap:.10g} * line('{name}').capainst")
        if replaces:
            el["replaces"] = replaces
        lines.append(el)

    names: set[str] = set()  # the 334-node system has parallel circuits
    for a, b, cap, x in data.line_t:
        add_line(_unique(f"t{a}_{b}", names), a, b, cap, x)
    seen: dict[str, int] = {}
    for a, b, cap, x, ic in data.cand_t:
        base = f"t{a}_{b}"
        seen[base] = seen.get(base, 0) + 1
        add_line(f"{base}_c{seen[base]}", a, b, cap, x, cost=ic)
    for a, b, cap, r, x in data.fixed_d + data.repl_d:
        add_line(f"d{a}_{b}", a, b, cap, x, r_pu=r)
    for a, b, cap, r, x, ic in data.alt_d:
        add_line(f"d{a}_{b}_r", a, b, cap, x, r_pu=r, cost=ic, replaces=f"d{a}_{b}")
    for a, b, cap, r, x, ic in data.new_d:
        add_line(f"d{a}_{b}_n", a, b, cap, x, r_pu=r, cost=ic)

    gens: list[dict[str, Any]] = []
    profiles: list[dict[str, Any]] = []
    used: set[str] = set()
    for n, cap, c in data.gen_t + (data.gen_d if dg else []):
        el = {
            "uid": len(gens) + 1,
            "name": _unique(f"g{n}", used),
            "bus": _node_bus(n),
            "pmin": 0.0,
            "pmax": cap,
            "gcost": c,
        }
        if n not in t_nodes:  # eqs. (31)-(32): |Q| <= S
            el.update({"qmin": -cap, "qmax": cap})
        gens.append(el)
    for n, cap, ic in data.wind_t + (data.wind_d if dg else []):
        name = _unique(f"w{n}", used)
        gens.append(
            {
                "uid": len(gens) + 1,
                "name": name,
                "bus": _node_bus(n),
                "type": "wind",
                "pmin": 0.0,
                "gcost": 0.0,
                "capacity": 0.0,
                "expcap": 1.0,
                "expmod": cap,
                "capmax": cap,
                "annual_capcost": ic,
            }
        )
        if n not in t_nodes and dg_q == "box":
            # upper relaxation of eqs. (36), (38): |Q| <= S instead of
            # |Q| <= mu_W x installed (gtopt Q bounds are fixed numbers)
            gens[-1].update({"qmin": -cap, "qmax": cap})
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{name}_profile",
                "generator": name,
                "profile": [[wf(n)]],
            }
        )
        budget_terms.append(f"{ic:.10g} * generator('{name}').capainst")
    demands: list[dict[str, Any]] = []
    for n, pd, c in data.demand_t:
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": f"d{n}",
                "bus": _node_bus(n),
                "lmax": [[pd * v for v in lf(n)]],
                "fcost": c,
            }
        )
    for n, pd, c, pf in data.demand_d:
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": f"d{n}",
                "bus": _node_bus(n),
                "lmax": [[pd * v for v in lf(n)]],
                "fcost": c,
                "power_factor": pf,
            }
        )
    ucs: list[dict[str, Any]] = []
    if budget is not None:
        ucs.append(
            {
                "uid": 1,
                "name": "budget",
                "constraint_type": "raw",
                "expression": " + ".join(budget_terms)
                + f" <= {budget:.6f}, for(stage = 1, block = 1)",
            }
        )
    system: dict[str, Any] = {
        "name": "itdep36",
        "bus_array": buses,
        "line_array": lines,
        "generator_array": gens,
        "demand_array": demands,
        "generator_profile_array": profiles,
    }
    if ucs:
        system["user_constraint_array"] = ucs
    model: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "use_line_losses": False,
        "network_model": "lindistflow",
        "ldf_voltage_max": 50.0,
        "ldf_boundary_q": "free",
        "mva_polygon_sides": 4,
        "ldf_radiality": radiality,
        "candidate_line_kvl_disjunctive": True,
        "kirchhoff_mode": "node_angle",
        "demand_fail_cost": max(c for *_, c in data.demand_t),
        "scale_objective": 1000,
    }
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": model,
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": blocks,
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": len(blocks)}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


def _by_uid(out_dir: Path, cls: str, stem: str) -> dict[int, dict[int, float]]:
    """``{uid: {block uid: value}}`` of the long gtopt output stream
    ``<cls>/<stem>`` (block 0 for stage values), read through
    :mod:`gtopt_shared.output_reader` (every ``output_partition``)."""
    out: dict[int, dict[int, float]] = {}
    df = output_reader.read_stream_pandas(out_dir, f"{cls}/{stem}")
    if df is None:
        return out
    for uid, block, value in zip(df["uid"], df["block"], df["value"], strict=True):
        blk = out.setdefault(int(uid), {})
        v = 0.0 if math.isnan(value) else float(value)
        blk[int(block)] = blk.get(int(block), 0.0) + v
    return out


def _first(vals: dict[int, float]) -> float:
    return next(iter(vals.values()), 0.0)


def summarize(case: dict[str, Any], out: Path) -> dict[str, Any]:
    """Table II split (10^6 $) of a gtopt run of *case* in *out*."""
    sysd = case["system"]
    dur = {
        int(b["uid"]): float(b["duration"]) for b in case["simulation"]["block_array"]
    }
    t_buses = {b["name"] for b in sysd["bus_array"] if b["voltage"] == KV_T}
    res: dict[str, list[float]] = {
        k: [0.0, 0.0]
        for k in (
            "generation_investment",
            "network_investment",
            "production",
            "load_shedding",
        )
    }
    built: list[str] = []
    cap_g = _by_uid(out, "Generator", "capainst_sol")
    cap_l = _by_uid(out, "Line", "capainst_sol")
    gen = _by_uid(out, "Generator", "generation_sol")
    fail = _by_uid(out, "Demand", "fail_sol")
    for g in sysd["generator_array"]:
        lvl = 0 if g["bus"] in t_buses else 1
        uid = int(g["uid"])
        if "annual_capcost" in g:
            cap = _first(cap_g.get(uid, {}))
            res["generation_investment"][lvl] += cap * float(g["annual_capcost"])
            if cap > 1e-6:
                built.append(f"{g['name']}={cap:.1f}MVA")
        res["production"][lvl] += sum(
            float(g.get("gcost", 0.0)) * x * dur[b] for b, x in gen.get(uid, {}).items()
        )
    for ln in sysd["line_array"]:
        if "annual_capcost" not in ln:
            continue
        cap = _first(cap_l.get(int(ln["uid"]), {}))
        lvl = 0 if ln["bus_a"] in t_buses and ln["bus_b"] in t_buses else 1
        res["network_investment"][lvl] += cap * float(ln["annual_capcost"])
        if cap > 1e-6:
            built.append(ln["name"])
    for dmd in sysd["demand_array"]:
        lvl = 0 if dmd["bus"] in t_buses else 1
        res["load_shedding"][lvl] += sum(
            float(dmd["fcost"]) * x * dur[b]
            for b, x in fail.get(int(dmd["uid"]), {}).items()
        )
    table = {k: (v[0] / 1e6, v[1] / 1e6) for k, v in res.items()}
    total_t = sum(v[0] for v in table.values())
    total_d = sum(v[1] for v in table.values())
    table["total"] = (total_t, total_d)
    return {"table": table, "total": total_t + total_d, "built": built}


def case_variant(case: dict[str, Any]) -> str:
    """``"dg"`` when *case* has expandable distribution generators."""
    sysd = case["system"]
    d_buses = {b["name"] for b in sysd["bus_array"] if b["voltage"] == KV_D}
    dg = any(
        "annual_capcost" in g and g["bus"] in d_buses for g in sysd["generator_array"]
    )
    return "dg" if dg else "no_dg"


def _print_summary(summ: dict[str, Any], variant: str | None) -> None:
    if variant is None:  # no published split (e.g. the 334-node system)
        for k, (t, d) in summ["table"].items():
            print(f"{k:24s} T {t:9.3f} D {d:9.3f}")
        print(f"total {summ['total']:.3f}")
        print("built:", ", ".join(summ["built"]))
        return
    paper = PAPER_TABLE_II[variant]
    print(f"{'item':24s} {'T':>9s} {'D':>9s} {'paper T':>9s} {'paper D':>9s}")
    for k, (t, d) in summ["table"].items():
        pt, pd = paper[k]
        print(f"{k:24s} {t:9.3f} {d:9.3f} {pt:9.3f} {pd:9.3f}")
    ref = PAPER_TOTAL[variant]
    diff = 100.0 * (summ["total"] - ref) / ref
    print(f"total {summ['total']:.3f} vs paper {ref:.3f} ({diff:+.2f} %)")
    print("built:", ", ".join(summ["built"]))


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(prog="opendss2gtopt-bench-itdep", description=__doc__)
    ap.add_argument("-o", "--output", type=Path, required=True)
    ap.add_argument("--data", type=Path, help="folder of the 36-node workbook")
    ap.add_argument(
        "--data-file",
        type=Path,
        help="use this workbook as is, without the SHA-256 check of the "
        "published file (modified or synthetic data)",
    )
    ap.add_argument("--dg", action="store_true", help="existing + candidate DG")
    ap.add_argument(
        "--dg-q",
        choices=("zero", "box"),
        default="zero",
        help="reactive range of the wind DG: unity power factor (zero, a "
        "restriction of the paper's |Q| <= mu x S) or |Q| <= S (box, a "
        "relaxation)",
    )
    ap.add_argument(
        "--conditions",
        type=int,
        help="keep the K longest operating conditions per season (reduced)",
    )
    ap.add_argument(
        "--growth-scenarios",
        help="comma list of long-term scenarios to keep (default all: 1,2,3)",
    )
    ap.add_argument("--no-budget", action="store_true")
    ap.add_argument(
        "--budget",
        type=float,
        default=BUDGET,
        help=f"annual investment budget [$] (default {BUDGET:.0f}, the "
        "36-node system's)",
    )
    ap.add_argument("--no-radiality", action="store_true")
    ap.add_argument("--name", default="itdep36")
    ap.add_argument(
        "--summarize", type=Path, help="gtopt output dir of the written case"
    )
    ap.add_argument(
        "--no-reference",
        action="store_true",
        help="summary without Table II of the 36-node system (e.g. for the "
        "334-node workbook)",
    )
    args = parse_args_checked(ap, argv)
    args.output.mkdir(parents=True, exist_ok=True)
    case_path = args.output / f"{args.name}.json"
    if args.summarize:
        case = json.loads(case_path.read_text(encoding="utf-8"))
        variant = None if args.no_reference else case_variant(case)
        _print_summary(summarize(case, args.summarize), variant)
        return 0
    data = parse(args.data_file or fetch(args.data))
    omegas = (
        tuple(int(x) for x in args.growth_scenarios.split(","))
        if args.growth_scenarios
        else None
    )
    case = build(
        data,
        dg=args.dg,
        dg_q=args.dg_q,
        per_season=args.conditions,
        growth_scenarios=omegas,
        budget=None if args.no_budget else args.budget,
        radiality=not args.no_radiality,
    )
    case_path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    nb = len(case["simulation"]["block_array"])
    nbin = sum(1 for ln in case["system"]["line_array"] if "annual_capcost" in ln)
    print(f"{case_path}: {nb} blocks, {nbin} candidate lines (binary)")
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
