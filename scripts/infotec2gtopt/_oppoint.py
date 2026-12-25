# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""AC operating points of every block of a gtopt dispatch.

From a solved gtopt case (``Generator/generation_sol``,
``Demand/load_sol``, expansion ``capainst_sol``) and the Infotécnica
network (``network.json`` + ``ac_extras.json`` + the name ``mapping.csv``)
this builds, vectorised over **every** (scenario, stage, block):

* ``units.parquet`` -- per committed unit: ``scenario, stage, block,
  unit, bus, p, pmax, vset, pv, slack``: the gtopt generation of the
  matched gtopt generator split over its Infotécnica units by Pmax (or by
  the mapping ``share``);
* ``injections.parquet`` -- per bus: ``p_gen, p_load, q_load,
  p_unmatched, p, q``: load P of each gtopt bus distributed over its
  Infotécnica buses (equal split, or the mapping ``share``), load Q from
  a power factor per voltage class (an assumption), and the generation
  of unmatched gtopt generators placed at their bus;
* ``network_stage_<uid>.json`` -- the static network with the in-service
  state of the stage (commissioning dates against the stage start date,
  normally-open elements as given by Infotécnica), one file per distinct
  state, ``stages.json`` mapping stage uid -> file;
* ``oppoint_report.json`` -- unmatched generators / buses (MW per
  block), candidates built per stage.

Nothing here assumes one representative block: an AC validation loops
over all rows (``--blocks`` only narrows it for quick runs).
"""

from __future__ import annotations

import json
import logging
import math
import re
from collections import Counter, defaultdict
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from datetime import date, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.results_reader import GtoptResults
from infotec2gtopt._quality import to_json
from infotec2gtopt._writer import (
    _ABBREV,
    read_mapping,
    split_abbreviated,
    unit_index,
    units_for,
)

logger = logging.getLogger(__name__)

#: Default voltage set points [p.u.] by bus voltage class (kV >= key).
DEFAULT_VSET: tuple[tuple[float, float], ...] = (
    (345.0, 1.02),
    (154.0, 1.01),
    (0.0, 1.0),
)


@dataclass
class OpOptions:
    """Operating-point assumptions (all documented as such)."""

    start_date: date | None = None  # date of the first block
    load_pf: float = 0.98  # lagging (inductive) load power factor
    load_pf_by_class: tuple[tuple[float, float], ...] = ()  # (kV >=, pf)
    vset_by_class: tuple[tuple[float, float], ...] = DEFAULT_VSET
    slack: str | None = None  # unit name; default largest committed unit
    blocks: Sequence[int] | None = None  # block uids (quick runs only)
    min_p: float = 1e-6  # MW below which a unit counts as off
    drop_buses: frozenset[str] = frozenset()  # gtopt buses left out (override)
    #: least name score of the fuzzy placement of an unmapped case bus
    #: (0 disables it); ties split the bus evenly.
    fuzzy_min_score: float = 0.9
    #: a bus whose branches' ratings add up to less than its largest
    #: |P| / ``radial_factor`` (a load or plant mapped behind a station-service
    #: or tiny transformer) gets its injections moved to the other end of
    #: that branch (0 disables it)
    radial_factor: float = 1.5
    #: also move the injections of a pocket of buses behind one branch
    #: (a bridge) rated below its peak net |P| / ``radial_factor`` to the
    #: bridge's other end (``relocated_pockets`` in the report: one row
    #: per pocket with the MW moved, from -> to).  False = single buses only.
    relocate_pockets: bool = True
    #: also write the per-case AC inputs of gtopt's feat/ac-transmission
    #: fields (Generator.vset, Demand.qload) under ``ac_fields/``
    ac_fields: bool = False
    #: lines below this |z| [p.u. on 100 MVA] share one voltage set point
    vcluster_z_pu: float = 2e-3
    #: measured withdrawals per network bus (CSV ``bus,block,mw``): the
    #: demand of a placed case bus is spread over the measured buses
    #: electrically nearest to it, in proportion to their measured MW of
    #: the block (``demand_split`` in the report); None = mapped bus only
    demand_weights: Path | None = None


def class_value(
    table: Sequence[tuple[float, float]], kv: float, default: float
) -> float:
    """Value of the first ``(kv_min, value)`` row with ``kv >= kv_min``."""
    for kv_min, v in sorted(table, key=lambda r: -r[0]):
        if kv >= kv_min:
            return v
    return default


def q_from_pf(p: np.ndarray | float, pf: float) -> Any:
    """Reactive power of a load at power factor ``pf`` (sign: + lagging)."""
    sign = 1.0 if pf > 0 else -1.0
    a = max(min(abs(pf), 1.0), 1e-6)
    return p * math.tan(math.acos(a)) * sign


def stage_dates(case: GtoptCase, start: date | None) -> dict[int, date | None]:
    """Start date of every stage (block durations accumulated)."""
    g = case.grid
    out: dict[int, date | None] = {}
    hours = np.cumsum([0.0, *g.durations])
    for st in g.stages:
        out[st.uid] = (
            None
            if start is None
            else start + timedelta(hours=float(hours[st.first_block]))
        )
    return out


@dataclass
class Mapping_:
    """gtopt names -> Infotécnica uids with shares."""

    gen: dict[str, list[tuple[int, float]]] = field(default_factory=dict)
    bus: dict[str, list[tuple[int, float]]] = field(default_factory=dict)


def build_mapping(rows: list[dict[str, Any]]) -> Mapping_:
    """Group mapping rows by gtopt name; shares normalised per name.

    Units without an explicit share are weighted by Pmax; buses without
    one split equally."""
    gen: dict[str, list[tuple[int, float]]] = defaultdict(list)
    bus: dict[str, list[tuple[int, float]]] = defaultdict(list)
    for r in rows:
        name = str(r.get("match_name") or "").strip()
        if not name:
            continue
        share = _float(r.get("share"))
        if r.get("kind") == "unit":
            w = share if share is not None else (_float(r.get("pmax")) or 1.0)
            gen[name].append((int(r["uid"]), w))
        elif r.get("kind") == "bus":
            bus[name].append((int(r["uid"]), share if share is not None else 1.0))
    out = Mapping_()
    for src, dst in ((gen, out.gen), (bus, out.bus)):
        for name, items in src.items():
            tot = sum(w for _, w in items) or 1.0
            dst[name] = [(u, w / tot) for u, w in items]
    return out


def _by_pmax(rows: list[dict[str, Any]]) -> list[tuple[int, float]]:
    """Unit uids with shares by Pmax (equal when unknown)."""
    w = [(int(r["uid"]), _float(r.get("pmax")) or 1.0) for r in rows]
    tot = sum(v for _, v in w)
    return [(u, v / tot) for u, v in w]


def _float(v: Any) -> float | None:
    try:
        f = float(v)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _name_of(elements: list[dict[str, Any]], ref: Any) -> str | None:
    for e in elements:
        if ref in (e.get("uid"), e.get("name")):
            return str(e.get("name"))
    return None


def _sealed_buses(
    case: GtoptCase,
    buses: list[dict[str, Any]],
    gen_sol: dict[int, np.ndarray],
    load_sol: dict[int, np.ndarray],
    out: dict[str, Any],
    tol: float = 1e-3,
) -> set[str]:
    """Case buses no line touches whose own injections cancel in every
    block: gtopt internal buses of DC-coupled storage (PV + charging on
    one bus).  Their AC injection is zero, so they are left out; ``out``
    gets their energy (max MW through them)."""
    lines = case.elements("line_array")
    if not lines:
        return set()
    used = {_name_of(buses, ln.get(e)) for ln in lines for e in ("bus_a", "bus_b")}
    net: dict[str, np.ndarray] = {}
    through: dict[str, float] = defaultdict(float)
    for kind, sol, sign in (
        ("generator_array", gen_sol, 1.0),
        ("demand_array", load_sol, -1.0),
    ):
        for el in case.elements(kind):
            bname = _name_of(buses, el.get("bus")) or str(el.get("bus"))
            arr = sol.get(int(el["uid"]))
            if bname in used or arr is None:
                continue
            net[bname] = net.get(bname, 0.0) + sign * arr
            through[bname] = max(through[bname], float(np.abs(arr).max()))
    sealed = {b for b, v in net.items() if float(np.abs(v).max()) <= tol}
    out.update({b: round(through[b], 3) for b in sorted(sealed)})
    return sealed


def _relocate_radial(
    sys_: dict[str, Any],
    units: dict[int, dict[str, Any]],
    unit_p: Mapping[int, np.ndarray],
    by_bus: tuple[dict[int, np.ndarray], ...],
    factor: float,
) -> dict[str, str]:
    """Move the injections of a bus whose branches together are rated too
    small for them (a plant mapped to a station-service bus) to the other
    end of its largest branch (units too: their ``bus`` changes in
    the network JSON).  Repeats while something moves (chains)."""
    names = {int(b["uid"]): str(b["name"]) for b in sys_["bus_array"]}
    moved: dict[str, str] = {}
    for _ in range(4):
        adj: dict[int, list[tuple[int, float]]] = defaultdict(list)
        for ln in sys_["line_array"]:
            if ln.get("active", 1) in (0, False):
                continue
            a, b = int(ln["bus_a"]), int(ln["bus_b"])
            rate = float(ln.get("tmax_ab") or 0.0)
            adj[a].append((b, rate))
            adj[b].append((a, rate))
        peak: dict[int, float] = defaultdict(float)
        for uid, arr in unit_p.items():
            peak[int(units[uid]["bus"])] += float(np.abs(arr).max())
        for table in by_bus:
            for bus, arr in table.items():
                peak[bus] += float(np.abs(arr).max())
        step: dict[int, int] = {}
        for bus, p in peak.items():
            nb = adj.get(bus, [])
            cap = sum(rate for _, rate in nb)
            if nb and all(r > 0 for _, r in nb) and cap * factor < p:
                to = max(nb, key=lambda t: t[1])[0]
                if names.get(to, str(to)) not in moved:  # no ping-pong
                    step[bus] = to
        if not step:
            break
        for uid in unit_p:
            bus = int(units[uid]["bus"])
            if bus in step:
                units[uid]["bus"] = step[bus]
        for table in by_bus:
            for bus in [b for b in table if b in step]:
                arr = table.pop(bus)
                if step[bus] in table:
                    table[step[bus]] = table[step[bus]] + arr
                else:
                    table[step[bus]] = arr
        for src, dst in step.items():
            moved[names.get(src, str(src))] = names.get(dst, str(dst))
    return moved


def _bridges(
    nodes: list[int], adj: Mapping[int, list[tuple[int, int]]]
) -> list[tuple[int, int, int, list[int]]]:
    """Bridges of a multigraph: (parent, child, edge, buses on the child
    side) for each edge whose removal cuts off the child's DFS subtree
    (iterative Tarjan; parallel circuits are never bridges)."""
    tin: dict[int, int] = {}
    low: dict[int, int] = {}
    order: list[int] = []
    out: list[tuple[int, int, int]] = []
    span: dict[int, tuple[int, int]] = {}
    t = 0
    for root in nodes:
        if root in tin:
            continue
        tin[root] = low[root] = t
        order.append(root)
        t += 1
        stack = [(root, -1, iter(adj.get(root, [])))]
        while stack:
            u, pe, it = stack[-1]
            for v, e in it:
                if e == pe:
                    continue
                if v in tin:
                    low[u] = min(low[u], tin[v])
                    continue
                tin[v] = low[v] = t
                order.append(v)
                t += 1
                stack.append((v, e, iter(adj.get(v, []))))
                break
            else:
                stack.pop()
                span[u] = (tin[u], t)
                if stack:
                    p = stack[-1][0]
                    low[p] = min(low[p], low[u])
                    if low[u] > tin[p]:
                        out.append((p, u, pe))
    return [(p, c, e, order[span[c][0] : span[c][1]]) for p, c, e in out]


def _relocate_pockets(
    sys_: dict[str, Any],
    units: dict[int, dict[str, Any]],
    unit_p: Mapping[int, np.ndarray],
    p_load: dict[int, np.ndarray],
    p_unm: dict[int, np.ndarray],
    factor: float,
) -> list[dict[str, Any]]:
    """Move every injection of a pocket of buses that hangs on one branch
    (a bridge) rated below its peak net |P| / ``factor`` to the bridge's
    other end: a plant behind a 75 kVA station-service transformer
    because its real tap is missing in the data (``TAP ESTRUCTURA
    N°248`` is named by no host line).  Largest pockets first.  Returns
    one row per pocket: the bridge, the bus at its pocket end (``from``)
    and at the other end (``to``), the buses moved and the peak MW of
    generation, load and net injection moved."""
    names = {int(b["uid"]): str(b["name"]) for b in sys_["bus_array"]}
    adj: dict[int, list[tuple[int, int]]] = defaultdict(list)
    lines = [ln for ln in sys_["line_array"] if ln.get("active", 1) not in (0, False)]
    for e, ln in enumerate(lines):
        a, b = int(ln["bus_a"]), int(ln["bus_b"])
        adj[a].append((b, e))
        adj[b].append((a, e))
    half = len(names) / 2.0
    moved: list[dict[str, Any]] = []
    by_bus_units: dict[int, list[int]] = defaultdict(list)
    for uid in unit_p:
        by_bus_units[int(units[uid]["bus"])].append(uid)
    found = [x for x in _bridges(sorted(names), adj) if len(x[3]) < half]
    for p, c, e, side in sorted(found, key=lambda x: -len(x[3])):
        rate = float(lines[e].get("tmax_ab") or 0.0)
        if rate <= 0:
            continue
        gen = sum((unit_p[u] for b in side for u in by_bus_units.get(b, [])), 0.0)
        load = sum((p_load[b] for b in side if b in p_load), 0.0)
        load = load + sum((p_unm[b] for b in side if b in p_unm), 0.0)
        peak = float(np.abs(np.asarray(gen) - np.asarray(load)).max(initial=0.0))
        if rate * factor >= peak:
            continue
        for b in side:
            for u in by_bus_units.pop(b, []):
                units[u]["bus"] = p
                by_bus_units[p].append(u)
            for table in (p_load, p_unm):
                if b in table:
                    arr = table.pop(b)
                    table[p] = table[p] + arr if p in table else arr
        moved.append(
            {
                "bridge": str(lines[e].get("name") or e),
                "rate_mva": round(rate, 3),
                "from": names.get(c, str(c)),
                "to": names.get(p, str(p)),
                "buses": len(side),
                "gen_mw_max": round(float(np.max(gen, initial=0.0)), 3),
                "load_mw_max": round(float(np.max(load, initial=0.0)), 3),
                "net_mw_peak": round(peak, 3),
            }
        )
        logger.info(
            "oppoint: pocket behind %s (%g MVA): %d buses, %s -> %s, "
            "peak %.3f MW net (gen %.3f, load %.3f)",
            moved[-1]["bridge"],
            rate,
            len(side),
            moved[-1]["from"],
            moved[-1]["to"],
            peak,
            moved[-1]["gen_mw_max"],
            moved[-1]["load_mw_max"],
        )
    return moved


def vset_by_cluster(
    planning: dict[str, Any], opts: OpOptions, base: float = 100.0
) -> dict[int, float]:
    """Voltage set point of every network bus: the kV-class value of the
    highest-voltage bus of its cluster of near-zero-impedance lines (the
    rule ``acflow`` applies), so units across a bus coupler agree."""
    sys_ = planning["system"]
    kv = {int(b["uid"]): float(b.get("voltage") or 0.0) for b in sys_["bus_array"]}
    parent = {u: u for u in kv}

    def find(a: int) -> int:
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for ln in sys_["line_array"]:
        if ln.get("type") == "transformer" or ln.get("active", 1) in (0, False):
            continue
        a, b = int(ln["bus_a"]), int(ln["bus_b"])
        z = math.hypot(
            float(ln.get("resistance") or 0), float(ln.get("reactance") or 0)
        )
        if kv.get(a) and z * base / kv[a] ** 2 < opts.vcluster_z_pu:
            parent[find(a)] = find(b)
    top: dict[int, float] = defaultdict(float)
    for u, v in kv.items():
        top[find(u)] = max(top[find(u)], v)
    return {u: class_value(opts.vset_by_class, top[find(u)], 1.0) for u in kv}


def _write_ac_fields(
    out_dir: Path,
    case: GtoptCase,
    planning: dict[str, Any],
    opts: OpOptions,
    gen_bus: Mapping[int, int],
    dem_bus: Mapping[int, int],
    bus_kv: Mapping[int, float],
) -> dict[str, Any]:
    """``ac_fields/fields.json`` (Generator.vset per case generator, the
    Demand.qload file name per demand) and ``ac_fields/Demand/qload.parquet``
    (long form: stage, block, uid, value).  qload = lmax · tan(acos pf)
    with the load power factor of the demand's network bus class, so the
    served share gives Q = P · tan(acos pf)."""
    d = out_dir / "ac_fields"
    (d / "Demand").mkdir(parents=True, exist_ok=True)
    vset = vset_by_cluster(planning, opts)
    g = case.grid
    stage_uids = np.array([st.uid for st in g.stages])[g.stage_of_block()]
    rows = []
    for dem in case.elements("demand_array"):
        uid = int(dem["uid"])
        if uid not in dem_bus:
            continue
        pf = class_value(
            opts.load_pf_by_class, bus_kv.get(dem_bus[uid], 0.0), opts.load_pf
        )
        lmax = case.field("Demand", dem, "lmax", 0.0)[0]
        rows.append(
            pd.DataFrame(
                {
                    "stage": stage_uids,
                    "block": np.array(g.block_uids),
                    "uid": uid,
                    "value": q_from_pf(np.nan_to_num(lmax), pf),
                }
            )
        )
    if rows:
        pd.concat(rows, ignore_index=True).to_parquet(
            d / "Demand" / "qload.parquet", index=False
        )
    fields = {
        "generator_vset": {str(u): vset[b] for u, b in sorted(gen_bus.items())},
        "demand_qload": {str(u): "qload" for u in sorted(dem_bus)},
    }
    (d / "fields.json").write_text(to_json(fields), encoding="utf-8")
    return {"generators": len(gen_bus), "demands": len(rows)}


_PLACE_HOPS = 3  # case-line hops searched to place an unmapped case bus


def read_weights(
    path: Path, bus_name: Mapping[int, str], block_uids: Sequence[int]
) -> dict[int, np.ndarray]:
    """Measured withdrawals ``bus,block,mw`` -> {network bus uid: MW per
    block position}.  Unknown bus names and blocks are skipped (logged);
    negative values count as withdrawals too (meter sign conventions)."""
    uid_of = {n: u for u, n in bus_name.items()}
    pos = {int(b): i for i, b in enumerate(block_uids)}
    df = pd.read_csv(path)
    out: dict[int, np.ndarray] = {}
    unknown: set[str] = set()
    for bus, blk, mw in df[["bus", "block", "mw"]].itertuples(index=False):
        uid = uid_of.get(str(bus))
        i = pos.get(int(blk))
        if uid is None:
            unknown.add(str(bus))
            continue
        if i is None:
            continue
        out.setdefault(uid, np.zeros(len(block_uids)))[i] += abs(float(mw))
    if unknown:
        logger.warning(
            "demand weights: %d bus names not in the network (e.g. %s)",
            len(unknown),
            ", ".join(sorted(unknown)[:5]),
        )
    return out


def _branch_pu(ln: Mapping[str, Any]) -> float:
    """|x| of a branch in p.u. on 100 MVA (ohm on its ``voltage``)."""
    kv = float(ln.get("voltage") or 0.0)
    x = abs(float(ln.get("reactance") or 0.0))
    return x * 100.0 / (kv * kv) if kv > 0 else x


def demand_split(
    system: Mapping[str, Any],
    main: set[int],
    anchors: Mapping[str, list[int]],
    weights: Mapping[int, np.ndarray],
    report: dict[str, Any],
) -> dict[str, tuple[list[int], np.ndarray]]:
    """Spread each mapped case bus's demand over measured buses.

    Every measured bus of the main island joins the case bus whose mapped
    (anchor) buses are electrically nearest (multi-source Dijkstra on |x|
    in p.u.).  Returns {case bus: (measured buses, shares per block)}, the
    shares of a block proportional to the measured MW (all zero when the
    block has no measurement: the mapped placement is kept then)."""
    import heapq  # noqa: PLC0415

    adj: dict[int, list[tuple[int, float]]] = defaultdict(list)
    for ln in system.get("line_array", ()):
        a, b = int(ln["bus_a"]), int(ln["bus_b"])
        if a in main and b in main:
            x = _branch_pu(ln)
            adj[a].append((b, x))
            adj[b].append((a, x))
    best: dict[int, tuple[float, str]] = {}
    heap: list[tuple[float, str, int]] = []
    for cb, buses in sorted(anchors.items()):
        for u in buses:
            heap.append((0.0, cb, u))
    heapq.heapify(heap)
    while heap:
        d, cb, u = heapq.heappop(heap)
        if u in best:
            continue
        best[u] = (d, cb)
        for v, x in adj.get(u, ()):
            if v not in best:
                heapq.heappush(heap, (d + x, cb, v))
    groups: dict[str, list[int]] = defaultdict(list)
    for u in sorted(weights):
        if u in best and np.any(weights[u]):
            groups[best[u][1]].append(u)
    out: dict[str, tuple[list[int], np.ndarray]] = {}
    rep: dict[str, Any] = {}
    for cb, buses in sorted(groups.items()):
        m = np.stack([weights[u] for u in buses], axis=1)
        tot = m.sum(axis=1, keepdims=True)
        w = np.divide(m, tot, out=np.zeros_like(m), where=tot > 0)
        out[cb] = (buses, w)
        rep[cb] = {
            "buses": len(buses),
            "blocks_measured": int((tot > 0).sum()),
            "max_distance_pu": round(max(best[u][0] for u in buses), 4),
        }
    report["demand_split"] = rep
    return out


def main_island(planning: dict[str, Any]) -> set[int]:
    """Bus uids of the largest connected component of a network JSON."""
    from infotec2gtopt._acflow import _islands  # noqa: PLC0415 - cycle

    comps = _islands(planning)
    return comps[0] if comps else set()


def fuzzy_bus(
    name: str, buses: Sequence[tuple[int, str, float]], min_score: float
) -> tuple[list[tuple[int, float]], float]:
    """Place a PLP / PLEXOS bus name (``LoAguirre220``, ``TO_Enlace220``)
    on network buses ``(uid, name, kV)`` of the same voltage (7 %) by
    :func:`~infotec2gtopt._repair.name_score`: the best score if at
    least ``min_score``, a substation before a ``TAP`` / ``CENTRAL`` bus,
    ties split evenly.  Returns (targets, score)."""
    from infotec2gtopt._repair import name_score  # noqa: PLC0415 - cycle

    base = re.sub(r"^TO_", "", name)
    words, kv = split_abbreviated(base)
    if kv is None or not words:
        return [], 0.0
    text = " ".join(_ABBREV.get(w, w) for w in words)
    best: list[tuple[float, int, int]] = []
    for uid, bname, bkv in buses:
        if abs(bkv - kv) > 0.07 * kv or bname.endswith("*"):
            continue
        site = bname.rsplit(" ", 1)[0]
        score = name_score(text, site)
        if score < min_score:
            continue
        plain = int(not re.match(r"(TAP|CENTRAL|EST)\b", site.upper()))
        best.append((score, plain, uid))
    if not best:
        return [], 0.0
    top = max(best)
    uids = sorted(u for s, p, u in best if (s, p) == top[:2])
    return [(u, 1.0 / len(uids)) for u in uids], top[0]


def _unit_sites(
    gens: list[dict[str, Any]],
    case_buses: list[dict[str, Any]],
    mp: Mapping_,
    units: dict[int, dict[str, Any]],
    rows: list[dict[str, Any]],
) -> dict[str, list[tuple[int, float]]]:
    """Case bus name -> Infotécnica buses at the case bus voltage in the
    substations of the matched units on it (shares by matched capacity).

    A case bus without a voltage in its name (``Name<kV>``), or whose
    units' substations have no bus at that voltage, gets none."""
    site_of: dict[int, str] = {}
    at_site: dict[str, list[tuple[float, int]]] = defaultdict(list)
    for r in rows:
        if r.get("kind") == "bus":
            site_of[int(r["uid"])] = str(r["site"])
            at_site[str(r["site"])].append((float(r["kv"] or 0.0), int(r["uid"])))
    w: dict[str, dict[int, float]] = defaultdict(lambda: defaultdict(float))
    for gen in gens:
        bname = _name_of(case_buses, gen.get("bus")) or ""
        kv = _kv_of_name(bname)
        if kv is None:
            continue
        for uid, share in mp.gen.get(str(gen.get("name")), []):
            if uid not in units:
                continue
            site = site_of.get(int(units[uid]["bus"]), "")
            hv = [b for k, b in at_site.get(site, []) if abs(k - kv) <= 0.07 * kv]
            if hv:
                cap = float(units[uid].get("pmax") or 0.0) or 1.0
                w[bname][hv[0]] += share * cap
    out = {}
    for bname, by_bus in w.items():
        tot = sum(by_bus.values())
        out[bname] = [(b, v / tot) for b, v in sorted(by_bus.items())]
    return out


def _kv_of_name(name: str) -> float | None:
    """Voltage of a ``Name<kV>[_suffix]`` case bus (``Polpaico220``)."""
    m = re.match(r"^\D.*?(\d+)(?:_.*)?$", name)
    return float(int(m.group(1))) if m and int(m.group(1)) > 0 else None


def build(
    net_dir: Path,
    case_json: Path,
    results_dir: Path,
    out_dir: Path,
    opts: OpOptions | None = None,
    mapping_csv: Path | None = None,
) -> dict[str, Any]:
    """Write the operating-point tables; returns the report."""
    opts = opts or OpOptions()
    out_dir.mkdir(parents=True, exist_ok=True)
    planning = json.loads((net_dir / "network.json").read_text(encoding="utf-8"))
    extras = json.loads((net_dir / "ac_extras.json").read_text(encoding="utf-8"))
    rows_m = read_mapping(mapping_csv or net_dir / "mapping.csv")
    mp = build_mapping(rows_m)
    by_key = unit_index(rows_m)
    case = GtoptCase.load(case_json)
    res = GtoptResults(results_dir, case.grid)
    g = case.grid
    sys_ = planning["system"]
    bus_kv = {int(b["uid"]): float(b.get("voltage") or 0.0) for b in sys_["bus_array"]}
    units = {int(u["uid"]): u for u in sys_["generator_array"]}

    # time axis (global block positions kept)
    stage_of = g.stage_of_block()
    keep = np.ones(g.n_blocks, dtype=bool)
    if opts.blocks:
        wanted = set(int(b) for b in opts.blocks)
        keep = np.array([u in wanted for u in g.block_uids])
    shape = (g.n_scenarios, g.n_blocks)

    report: dict[str, Any] = {
        "unmatched_generators": {},
        "unmatched_demand_buses": {},
        "unplaced_mw_max": 0.0,
        "relocated_buses": {},
        "matched_by_plant_key": 0,
        "dc_coupled_buses": {},
        "matches_rejected": Counter(),
        "matches_rejected_examples": {},
        "fuzzy_buses": {},
        "via_line_buses": {},
        "islanded_matches": {},
    }
    bus_name = {int(b["uid"]): str(b["name"]) for b in sys_["bus_array"]}
    main = main_island(planning)
    main_buses = [(u, bus_name[u], bus_kv[u]) for u in sorted(main)]
    unit_p: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(shape))
    p_load: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(shape))
    p_unm: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(shape))
    lost = np.zeros(shape)
    gen_bus: dict[int, int] = {}  # case generator uid -> network bus
    dem_bus: dict[int, int] = {}  # case demand uid -> network bus
    # an absent stream would read as zero dispatch
    needed = [("Generator", "generation_sol")]
    if case.elements("demand_array"):
        needed.append(("Demand", "load_sol"))
    res.require(*needed)
    gen_sol = res.blocks("Generator", "generation_sol")
    case_buses = case.elements("bus_array")
    load_sol = res.blocks("Demand", "load_sol")
    neighbours: dict[str, list[str]] = defaultdict(list)
    for ln in case.elements("line_array"):
        a = _name_of(case_buses, ln.get("bus_a"))
        b = _name_of(case_buses, ln.get("bus_b"))
        if a and b:
            neighbours[a].append(b)
            neighbours[b].append(a)
    sealed = _sealed_buses(
        case, case_buses, gen_sol, load_sol, report["dc_coupled_buses"]
    )
    at_units = _unit_sites(
        case.elements("generator_array"), case_buses, mp, units, rows_m
    )

    def in_main(got: list[tuple[int, float]] | None) -> list[tuple[int, float]]:
        """The buses of ``got`` in the main island, shares renormalised:
        an injection on another island never reaches the AC flow."""
        kept = [(u, s) for u, s in got or () if u in main]
        tot = sum(s for _, s in kept)
        return [(u, s / tot) for u, s in kept] if tot > 0 else []

    def place(bname: str) -> list[tuple[int, float]] | None:
        """Infotécnica buses of a case bus in the main island: mapped, else
        the buses of the matched units on it (a gtopt internal bus such as
        a DC-coupled battery's, or an unmatched bus with known plants)."""
        got = in_main(mp.bus.get(bname))
        if got:
            return got
        got = in_main(at_units.get(bname))
        if got:
            report["relocated_buses"][bname] = [uid for uid, _ in got]
            return got
        if opts.fuzzy_min_score > 0:
            got, score = fuzzy_bus(bname, main_buses, opts.fuzzy_min_score)
            if got:
                report["fuzzy_buses"][bname] = {
                    "score": score,
                    "buses": [bus_name[u] for u, _ in got],
                }
                return got
        # nearest case bus over case lines (breadth first, a few hops):
        # a plant behind its own step-up bus, or on an islanded site
        seen, front = {bname}, [bname]
        for _ in range(_PLACE_HOPS):
            nxt = []
            for cb in front:
                for nb in neighbours.get(cb, ()):
                    if nb in seen:
                        continue
                    seen.add(nb)
                    got = in_main(mp.bus.get(nb)) or in_main(at_units.get(nb))
                    if got:
                        report["via_line_buses"][bname] = nb
                        return got
                    nxt.append(nb)
            front = nxt
        return None

    for gen in case.elements("generator_array"):
        arr = gen_sol.get(int(gen["uid"]))
        if arr is None or not np.any(arr):
            continue
        name = str(gen.get("name"))
        bname = _name_of(case_buses, gen.get("bus"))
        if bname in sealed or bname in opts.drop_buses:
            continue
        targets = mp.gen.get(name)
        how = "mapping"
        if not targets:
            targets = _by_pmax(units_for(name, by_key))
            how = "plant_key"
        why = _implausible_match(gen, arr, targets, units)
        if why:
            report["matches_rejected"][why] += 1
            report["matches_rejected_examples"].setdefault(why, []).append(name)
            targets = []
        elif targets and how == "plant_key":
            report["matched_by_plant_key"] += 1
        if targets:
            # units on another island: their energy goes to the case bus
            kept = [(u, s) for u, s in targets if int(units[u]["bus"]) in main]
            if len(kept) < len(targets):
                report["islanded_matches"][name] = round(float(arr.max()), 3)
                tot = sum(s for _, s in kept)
                targets = [(u, s / tot) for u, s in kept] if tot > 0 else []
        if targets:
            gen_bus[int(gen["uid"])] = int(units[targets[0][0]]["bus"])
            for uid, share in targets:
                unit_p[uid] += arr * share
            continue
        report["unmatched_generators"][name] = round(float(arr.max()), 3)
        bname = _name_of(case_buses, gen.get("bus"))
        placed = place(bname or "")
        if placed:
            for uid, share in placed:
                p_unm[uid] += arr * share
        else:
            lost -= arr
    dem_rows: list[tuple[int, str, np.ndarray, list[tuple[int, float]]]] = []
    for dem in case.elements("demand_array"):
        arr = load_sol.get(int(dem["uid"]))
        if arr is None or not np.any(arr):
            continue
        bname = _name_of(case_buses, dem.get("bus")) or str(dem.get("bus"))
        if bname in sealed or bname in opts.drop_buses:
            continue
        placed = place(bname)
        if not placed:
            prev = report["unmatched_demand_buses"].get(bname, 0.0)
            report["unmatched_demand_buses"][bname] = round(prev + float(arr.max()), 3)
            lost += arr
            continue
        dem_rows.append((int(dem["uid"]), bname, arr, placed))
    split: dict[str, tuple[list[int], np.ndarray]] = {}
    if opts.demand_weights is not None:
        # every placed case bus anchors its measured neighbourhood, except
        # buses placed at their units' sites (a battery's internal bus)
        anchors = {
            b: [u for u, _ in placed]
            for _, b, _, placed in dem_rows
            if b not in report["relocated_buses"]
        }
        split = demand_split(
            sys_,
            main,
            anchors,
            read_weights(opts.demand_weights, bus_name, g.block_uids),
            report,
        )
    for duid, bname, arr, placed in dem_rows:
        dem_bus[duid] = placed[0][0]
        got = split.get(bname)
        if got is None:
            for uid, share in placed:
                p_load[uid] += arr * share
            continue
        buses, w = got  # w: (n_blocks, len(buses)), rows sum to 1 or 0
        tot = w.sum(axis=1)
        for uid, share in placed:  # blocks without measurements
            p_load[uid] += arr * (tot <= 0) * share
        for k, uid in enumerate(buses):
            p_load[uid] += arr * w[:, k]
    report["unplaced_mw_max"] = round(
        float(np.abs(lost).max()) if lost.size else 0.0, 3
    )

    if opts.radial_factor > 0:
        report["relocated_radial"] = _relocate_radial(
            sys_, units, unit_p, (p_load, p_unm), opts.radial_factor
        )
        if opts.relocate_pockets:
            report["relocated_pockets"] = _relocate_pockets(
                sys_, units, unit_p, p_load, p_unm, opts.radial_factor
            )

    # DC losses of the gtopt dispatch (for the AC-vs-DC comparison)
    loss = res.blocks("Line", "loss_sol")
    dc_loss = sum((a for a in loss.values()), np.zeros(shape))

    # slack unit: the named one, else the largest committed generator
    slack_uid = _slack(units, opts.slack, unit_p)
    report["slack_unit"] = units.get(slack_uid, {}).get("name") if slack_uid else None

    scen = np.array(g.scenario_uids)
    stage_uids = np.array([st.uid for st in g.stages])
    blocks_u = np.array(g.block_uids)
    idx_s, idx_b = np.nonzero(np.broadcast_to(keep, shape))

    def frame(cols: dict[str, Any]) -> pd.DataFrame:
        return pd.DataFrame(cols)

    rows_u = []
    for uid, arr in sorted(unit_p.items()):
        vals = arr[idx_s, idx_b]
        on = vals > opts.min_p
        if not on.any():
            continue
        u = units[uid]
        bus = int(u["bus"])
        kv = bus_kv.get(bus, 0.0)
        qmin, qmax = u.get("qmin"), u.get("qmax")
        pv = qmin is not None and qmax is not None and float(qmax) > float(qmin)
        n = int(on.sum())
        rows_u.append(
            frame(
                {
                    "scenario": scen[idx_s[on]],
                    "stage": stage_uids[stage_of[idx_b[on]]],
                    "block": blocks_u[idx_b[on]],
                    "unit": np.full(n, uid),
                    "bus": np.full(n, bus),
                    "p": vals[on],
                    "pmax": np.full(n, float(u.get("pmax") or 0.0)),
                    "vset": np.full(n, class_value(opts.vset_by_class, kv, 1.0)),
                    "pv": np.full(n, pv),
                    "slack": np.full(n, uid == slack_uid),
                }
            )
        )
    units_df = (
        pd.concat(rows_u, ignore_index=True)
        if rows_u
        else pd.DataFrame(
            columns=["scenario", "stage", "block", "unit", "bus", "p", "pmax",
                     "vset", "pv", "slack"]
        )
    )  # fmt: skip
    units_df.to_parquet(out_dir / "units.parquet", index=False)

    rows_i = []
    gen_at: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(shape))
    for uid, arr in unit_p.items():
        gen_at[int(units[uid]["bus"])] += arr
    for bus in sorted(set(gen_at) | set(p_load) | set(p_unm)):
        pg = gen_at[bus][idx_s, idx_b] if bus in gen_at else np.zeros(len(idx_s))
        pl = p_load[bus][idx_s, idx_b] if bus in p_load else np.zeros(len(idx_s))
        pu = p_unm[bus][idx_s, idx_b] if bus in p_unm else np.zeros(len(idx_s))
        pf = class_value(opts.load_pf_by_class, bus_kv.get(bus, 0.0), opts.load_pf)
        ql = q_from_pf(pl, pf)
        rows_i.append(
            frame(
                {
                    "scenario": scen[idx_s],
                    "stage": stage_uids[stage_of[idx_b]],
                    "block": blocks_u[idx_b],
                    "bus": np.full(len(idx_s), bus),
                    "p_gen": pg,
                    "p_load": pl,
                    "q_load": ql,
                    "p_unmatched": pu,
                    "p": pg + pu - pl,
                    "q": -ql,
                }
            )
        )
    inj = pd.concat(rows_i, ignore_index=True) if rows_i else pd.DataFrame()
    inj.to_parquet(out_dir / "injections.parquet", index=False)
    pd.DataFrame(
        {
            "scenario": scen[idx_s],
            "stage": stage_uids[stage_of[idx_b]],
            "block": blocks_u[idx_b],
            "dc_loss": dc_loss[idx_s, idx_b],
            "unplaced": lost[idx_s, idx_b],
        }
    ).to_parquet(out_dir / "blocks.parquet", index=False)

    report["stages"] = _stage_networks(planning, extras, case, opts, out_dir)
    report["candidates_built"] = _candidates(case, res)
    report["rows"] = {"units": len(units_df), "injections": len(inj)}
    if opts.ac_fields:
        report["ac_fields"] = _write_ac_fields(
            out_dir, case, planning, opts, gen_bus, dem_bus, bus_kv
        )
    (out_dir / "oppoint_report.json").write_text(to_json(report), encoding="utf-8")
    return report


#: gtopt ``type`` tags of the units that can hold the voltage reference.
_SYNCHRONOUS = {"hydro", "thermal", "geothermal"}


def _implausible_match(
    gen: dict[str, Any],
    arr: np.ndarray,
    targets: list[tuple[int, float]],
    units: Mapping[int, dict[str, Any]],
) -> str | None:
    """Why a name match cannot be right (``None``: plausible): the case
    generator dispatches more than 1.5x the matched units' Pmax, or the
    technologies differ (a PLP CCGT ``SAN_ISIDRO`` is no PMGD ``PFV SAN
    ISIDRO``)."""
    if not targets:
        return None
    us = [units[uid] for uid, _ in targets if uid in units]
    pmax = sum(float(u.get("pmax") or 0.0) for u in us)
    if pmax > 0 and float(arr.max()) > 1.5 * pmax + 1.0:
        return "pmax"
    kind = str(gen.get("type") or "")
    kinds = {str(u.get("type") or "") for u in us}
    if kind in _TECH and kinds & set(_TECH) and not kinds & _TECH[kind]:
        return "technology"
    return None


#: Compatible unit types per case generator type.
_TECH: dict[str, set[str]] = {
    "solar": {"solar"},
    "wind": {"wind"},
    "hydro": {"hydro"},
    "thermal": {"thermal", "geothermal"},
    "storage": {"storage", "solar", "wind"},
}


def _slack(
    units: Mapping[int, dict[str, Any]],
    name: str | None,
    unit_p: Mapping[int, np.ndarray],
) -> int | None:
    if name:
        key = name.lower()
        for uid, u in units.items():
            if key in str(u.get("name", "")).lower():
                return uid
    committed = [uid for uid in unit_p if np.any(unit_p[uid] > 0)]
    if not committed:
        return None
    sync = [uid for uid in committed if units[uid].get("type") in _SYNCHRONOUS]
    committed = sync or committed
    return max(committed, key=lambda uid: float(units[uid].get("pmax") or 0.0))


def _stage_networks(
    planning: dict[str, Any],
    extras: dict[str, Any],
    case: GtoptCase,
    opts: OpOptions,
    out_dir: Path,
) -> dict[str, Any]:
    """One static network per distinct in-service state of the stages."""
    dates = stage_dates(case, opts.start_date)
    br_x = extras.get("branches", {})
    un_x = extras.get("units", {})
    files: dict[str, str] = {}
    seen: dict[tuple[int, ...], str] = {}
    for st_uid, when in dates.items():
        off: list[int] = []
        for ln in planning["system"]["line_array"]:
            x = br_x.get(str(ln["uid"]), {})
            comm = x.get("commissioning")
            if when is not None and comm and date.fromisoformat(comm) > when:
                off.append(int(ln["uid"]))
        off_u: list[int] = []
        for g in planning["system"]["generator_array"]:
            comm = un_x.get(str(g["uid"]), {}).get("commissioning")
            if when is not None and comm and date.fromisoformat(comm) > when:
                off_u.append(-int(g["uid"]))
        key = tuple(off + off_u)
        if key not in seen:
            fname = f"network_stage_{st_uid}.json"
            p = json.loads(json.dumps(planning))
            for ln in p["system"]["line_array"]:
                if int(ln["uid"]) in off:
                    ln["active"] = 0
            for g in p["system"]["generator_array"]:
                if -int(g["uid"]) in off_u:
                    g["active"] = 0
            (out_dir / fname).write_text(to_json(p), encoding="utf-8")
            seen[key] = fname
        files[str(st_uid)] = seen[key]
    (out_dir / "stages.json").write_text(
        to_json(
            {
                "files": files,
                "dates": {k: v.isoformat() if v else None for k, v in dates.items()},
                "switching": "in service = commissioned by the stage start; "
                "Infotécnica cold-reserve transformers open; all else closed",
            }
        ),
        encoding="utf-8",
    )
    return {"files": files, "distinct": len(seen)}


def _candidates(case: GtoptCase, res: GtoptResults) -> dict[str, list[str]]:
    """Expansion candidates with installed capacity, per stage uid."""
    out: dict[str, list[str]] = defaultdict(list)
    for cls, arr_name in (("Generator", "generator_array"), ("Line", "line_array")):
        cap = res.stages(cls, "capainst_sol")
        names = {int(e["uid"]): str(e.get("name")) for e in case.elements(arr_name)}
        for uid, arr in cap.items():
            for k, st in enumerate(case.grid.stages):
                if np.any(arr[:, k] > 1e-6):
                    out[str(st.uid)].append(f"{cls}:{names.get(uid, uid)}")
    return dict(out)
