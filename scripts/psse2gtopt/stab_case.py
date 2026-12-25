# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The gtopt-stability network case (``<name>.net.json``) of a RAW file.

Same contract as :mod:`pf2gtopt.stab_network`: buses, pi branches
(MATPOWER: ratio ``tap`` and ``shift`` [deg] at ``bus_a``), generators,
P/Q demands, per unit on the system base, keyed by the **planning
uids** (bus = PSS/E number; generators, demands, lines by the planning
names ``g<bus>_<id>``, ``d<bus>_<id>``, ``l<i>_<j>_<ckt>``,
``t<i>_<j>_<ckt>``, ``t<i>_<j>_<k>_<ckt>_w<bus>``; units the DC planning
leaves out, e.g. synchronous condensers with ``PT <= 0``, get uids above
the planning's and a ``not_in_planning`` entry).

The case reproduces the RAW's solved load flow:

* PV / slack units (bus type 2 / 3) get ``v_set`` = the solved ``VM`` of
  their bus (remote regulation, Q limits already resolved in the RAW);
  units on PQ buses get ``qgen`` = ``QG``;
* loads: ``P = PL + IP·VM + YP·VM²``, ``Q = QL + IQ·VM − YQ·VM²``;
* shunts: fixed shunts, switched shunts at ``BINIT`` (their switching
  is a power-flow control, frozen in a dynamic run), branch end shunts
  ``GI, BI, GJ, BJ`` and transformer magnetising admittance (``CM``;
  ``CM = 2`` is on winding 1's nominal voltage ``NOMV1``);
* transformers: ratio ``t = WINDV`` (``CW = 1``), ``WINDV / BASKV``
  (``CW = 2``) or ``WINDV·NOMV / BASKV`` (``CW = 3``); impedance codes
  ``CZ = 1, 2, 3`` converted to the system base; a 2-winding unit is a
  branch with ``tap = t1/t2``, ``shift = ANG1`` and ``z·t2²``; a
  3-winding unit is a star (``VMSTAR``, ``ANSTAR``) with
  ``Z1 = ½(Z12 + Z31 − Z23)``, ... and winding ``k`` = ``bus_k → star``
  with ``tap = t_k``, ``shift = ANG_k``; ``STAT`` 2 / 3 / 4 leaves
  winding 2 / 3 / 1 out;
* a generator's step-up transformer (``RT, XT``) is not converted: a
  ``not_modeled`` entry.

Data repairs are recorded per element (``network_repair_array``), as in
pf2gtopt: ``z_floor``, ``outside_island``, ``reference_demoted``.
"""

from __future__ import annotations

import cmath
import math
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from typing import Any

from .ac_raw import AcCase, AcTransformer, AcWinding
from .gtopt_writer import STAR_BUS_OFFSET


@dataclass
class StabCase:
    """The ``NetworkCase`` dict, the unit map and the repairs."""

    case: dict[str, Any]
    #: generator uid -> (PSS/E bus, machine id)
    units: dict[int, tuple[int, str]] = field(default_factory=dict)
    repairs: list[dict[str, Any]] = field(default_factory=list)
    #: star bus uid -> the RAW's solved star voltage (VMSTAR, ANSTAR)
    star_voltage: dict[int, complex] = field(default_factory=dict)

    def repair(
        self, element: str, uid: int | None, name: str, kind: str, detail: str = ""
    ) -> None:
        """Record one ``network_repair_array`` entry."""
        rec: dict[str, Any] = {"element": element}
        if uid is not None:
            rec["uid"] = uid
        if name:
            rec["name"] = name
        rec["kind"] = kind
        if detail:
            rec["detail"] = detail
        self.repairs.append(rec)


def _ratio(w: AcWinding, cw: int, base_kv: float) -> float:
    if cw == 2 and base_kv > 0.0:
        return w.windv / base_kv
    if cw == 3 and base_kv > 0.0:
        return w.windv * (w.nomv or base_kv) / base_kv
    return w.windv


def z_sys(r: float, x: float, cz: int, s_pair: float, s_sys: float) -> complex:
    """Winding-pair impedance in p.u. on the system base (``CZ`` code)."""
    if cz == 1:
        return complex(r, x)
    base = s_pair if s_pair > 0.0 else s_sys
    if cz == 3:  # R = load loss [W], X = |Z| [p.u. on the pair base]
        r_pu = r / (base * 1e6)
        x_pu = math.sqrt(max(x * x - r_pu * r_pu, 0.0))
        return complex(r_pu, x_pu) * s_sys / base
    return complex(r, x) * s_sys / base


#: The 3-winding ``STAT`` code that takes one winding out: index -> code.
WINDING_OUT = (4, 2, 3)


def _magnetising(tr: AcTransformer, s_sys: float, base_kv: float) -> complex:
    """Magnetising admittance [p.u. system base] at winding 1's bus."""
    if tr.cm == 2:
        # no-load loss [W], exciting current [p.u. on SBASE1-2], both at
        # NOMV1 (0: the bus base voltage)
        base = tr.sb12 if tr.sb12 > 0.0 else s_sys
        nomv = tr.windings[0].nomv
        kv2 = (base_kv / nomv) ** 2 if nomv > 0.0 and base_kv > 0.0 else 1.0
        g = tr.mag1 / (s_sys * 1e6) * kv2
        y = tr.mag2 * base / s_sys * kv2
        return complex(g, -math.sqrt(max(y * y - g * g, 0.0)))
    return complex(tr.mag1, tr.mag2)


def _branch_rec(  # noqa: PLR0913
    uid: int,
    name: str,
    a: int,
    b: int,
    z: complex,
    b_ch: float,
    tap: float,
    shift: float,
    floors: tuple[float, float],
    out: StabCase,
) -> dict[str, Any]:
    tapped = abs(tap - 1.0) > 1e-12 or abs(shift) > 1e-12
    floor = floors[1] if tapped else floors[0]
    if abs(z) < floor:
        out.repair(
            "line",
            uid,
            name,
            "z_floor",
            f"|z| {abs(z):.3g} p.u. -> x {floor:g} p.u."
            + (f" (tap {tap:.4g}, shift {shift:g})" if tapped else ""),
        )
        z = complex(0.0, floor)
    rec: dict[str, Any] = {
        "uid": uid,
        "name": name,
        "bus_a": a,
        "bus_b": b,
        "r": z.real,
        "x": z.imag,
    }
    if abs(b_ch) > 1e-12:
        rec["b"] = b_ch
    if abs(tap - 1.0) > 1e-12:
        rec["tap"] = tap
    if abs(shift) > 1e-12:
        rec["shift"] = shift
    return rec


def _islands(live: set[int], edges: list[tuple[int, int]]) -> dict[int, int]:
    parent = {b: b for b in live}

    def find(u: int) -> int:
        while parent[u] != u:
            parent[u] = parent[parent[u]]
            u = parent[u]
        return u

    for a, b in edges:
        if a in parent and b in parent:
            ra, rb = find(a), find(b)
            if ra != rb:
                parent[ra] = rb
    return {b: find(b) for b in live}


def build_stab_case(  # noqa: PLR0912, PLR0913, PLR0915
    ac: AcCase,
    planning: dict[str, Any],
    name: str,
    *,
    island: str = "main",
    z_min: float = 1e-4,
    z_min_tap: float = 1e-3,
) -> StabCase:
    """The stability ``NetworkCase`` of ``ac``, keyed by ``planning``'s uids."""
    if island not in ("main", "all"):
        raise ValueError(f"island '{island}': expected main or all")
    out = StabCase(case={})
    sys_ = planning.get("system", {})
    # planning uids by name, in planning order: parallel circuits with the
    # same id (ACTIVSg2000's 'BL') share a name, each keeps its own uid
    uid_of: dict[str, dict[str, list[int]]] = {}
    for kind in ("generator", "demand", "line"):
        uid_of[kind] = defaultdict(list)
        for e in sys_.get(f"{kind}_array", []):
            uid_of[kind][e["name"]].append(e["uid"])
    next_uid = {
        kind: max((u for us in by_name.values() for u in us), default=0) + 1
        for kind, by_name in uid_of.items()
    }
    bus_name = {
        e["uid"]: e["name"]
        for e in sys_.get("bus_array", [])
        if isinstance(e.get("uid"), int) and isinstance(e.get("name"), str)
    }

    def uid_for(kind: str, ename: str) -> int:
        free = uid_of[kind].get(ename)
        if free:
            return free.pop(0)
        uid = next_uid[kind]
        next_uid[kind] += 1
        out.repair(kind, uid, ename, "not_in_planning")
        return uid

    for section, count in ac.unmodeled.items():
        out.repair(
            "case",
            None,
            section,
            "not_modeled",
            f"{count} record lines of {section} data left out (no AC model)",
        )
    s_sys = ac.sbase
    floors = (z_min, z_min_tap)
    bus_by = {b.number: b for b in ac.buses if b.ide != 4}
    shunt: dict[int, complex] = defaultdict(complex)  # MW + jMVAr at 1 p.u.
    lines: list[dict[str, Any]] = []

    for br in ac.branches:
        if br.status != 1 or br.i not in bus_by or br.j not in bus_by:
            continue
        ckt = f"sw{br.ckt}" if br.switch else br.ckt
        lname = f"l{br.i}_{br.j}_{ckt}".strip()
        uid = uid_for("line", lname)
        lines.append(
            _branch_rec(
                uid, lname, br.i, br.j, complex(br.r, br.x), br.b, 1.0, 0.0, floors, out
            )
        )
        shunt[br.i] += complex(br.gi, br.bi) * s_sys
        shunt[br.j] += complex(br.gj, br.bj) * s_sys

    star_buses: list[dict[str, Any]] = []
    star_idx = 0
    for tr in ac.transformers:
        ends = [tr.i, tr.j] + ([tr.k] if tr.k else [])
        if tr.status == 0 or any(b not in bus_by for b in ends):
            continue
        t = [
            _ratio(w, tr.cw, bus_by[b].base_kv)
            for w, b in zip(tr.windings, ends, strict=False)
        ]
        if not tr.k or tr.status != WINDING_OUT[0]:
            shunt[tr.i] += _magnetising(tr, s_sys, bus_by[tr.i].base_kv) * s_sys
        z12 = z_sys(tr.r12, tr.x12, tr.cz, tr.sb12, s_sys)
        if not tr.k:
            lname = f"t{tr.i}_{tr.j}_{tr.ckt}".strip()
            lines.append(
                _branch_rec(
                    uid_for("line", lname),
                    lname,
                    tr.i,
                    tr.j,
                    z12 * t[1] * t[1],
                    0.0,
                    t[0] / t[1],
                    tr.windings[0].ang,
                    floors,
                    out,
                )
            )
            continue
        z23 = z_sys(tr.r23, tr.x23, tr.cz, tr.sb23, s_sys)
        z31 = z_sys(tr.r31, tr.x31, tr.cz, tr.sb31, s_sys)
        zs = (
            0.5 * (z12 + z31 - z23),
            0.5 * (z12 + z23 - z31),
            0.5 * (z23 + z31 - z12),
        )
        star = STAR_BUS_OFFSET + star_idx
        star_idx += 1
        star_buses.append({"uid": star, "name": f"b{star}"})
        out.star_voltage[star] = cmath.rect(tr.vmstar, math.radians(tr.anstar))
        for w, (bus, z) in enumerate(zip(ends, zs, strict=True)):
            if tr.status == WINDING_OUT[w]:
                continue
            lname = f"t{tr.i}_{tr.j}_{tr.k}_{tr.ckt}_w{bus}".strip()
            lines.append(
                _branch_rec(
                    uid_for("line", lname),
                    lname,
                    bus,
                    star,
                    z,
                    0.0,
                    t[w],
                    tr.windings[w].ang,
                    floors,
                    out,
                )
            )

    for sh in ac.shunts:
        if sh.status == 1 and sh.bus in bus_by:
            shunt[sh.bus] += complex(sh.gl, sh.bl)

    # one synchronous island (as pf2gtopt --stab-island)
    live = set(bus_by) | {b["uid"] for b in star_buses}
    comp = _islands(live, [(ln["bus_a"], ln["bus_b"]) for ln in lines])
    gen_buses = {g.bus for g in ac.gens if g.status == 1 and g.bus in bus_by}
    if island == "main":
        sizes = Counter(comp.values())
        energised = {comp[b] for b in gen_buses} or set(sizes)
        best = max(energised, key=lambda c: (sizes[c], -c))
        keep = {b for b, c in comp.items() if c == best}
    else:
        keep = live

    buses: list[dict[str, Any]] = []
    slack_done = False
    refs = sorted(
        (b for b in bus_by.values() if b.ide == 3 and b.number in keep),
        key=lambda b: -b.base_kv,
    )
    slack_set = (
        {refs[0].number} if refs and island == "main" else {b.number for b in refs}
    )
    for b in ac.buses:
        if b.ide == 4:
            continue
        bname = f"b{b.number}"
        if b.number not in keep:
            out.repair("bus", b.number, bname, "outside_island")
            continue
        # the planning's bus name (unique: RAW names repeat, e.g. WECC 240)
        rec: dict[str, Any] = {"uid": b.number, "name": bus_name.get(b.number, bname)}
        if b.number in slack_set:
            rec["type"] = "slack"
            slack_done = True
        elif b.ide == 3:
            out.repair(
                "bus", b.number, bname, "reference_demoted", "one slack per case"
            )
        if b.base_kv > 0.0:
            rec["voltage"] = b.base_kv
        y = shunt.get(b.number, 0j)
        if abs(y.imag) > 1e-9:
            rec["b_shunt"] = y.imag
        if abs(y.real) > 1e-9:
            rec["g_shunt"] = y.real
        buses.append(rec)
    for sb in star_buses:
        if sb["uid"] in keep:
            buses.append({"uid": sb["uid"], "name": sb["name"]})
        else:
            out.repair("bus", sb["uid"], sb["name"], "outside_island")
    if not slack_done:
        raise ValueError("no slack bus (IDE 3) in the simulated island")

    kept_lines = []
    for ln in lines:
        if ln["bus_a"] in keep:
            kept_lines.append(ln)
        else:
            out.repair("line", ln["uid"], ln["name"], "outside_island")

    # one unit per PV / slack bus holds the voltage (the largest MBASE);
    # the others keep the RAW's solved QG, so each unit starts at its
    # own reactive output rather than an equal share of the bus total
    holder: dict[int, int] = {}  # bus -> index in ac.gens
    for k, g in enumerate(ac.gens):
        if g.status != 1 or g.bus not in bus_by or bus_by[g.bus].ide not in (2, 3):
            continue
        prev = holder.get(g.bus)
        if prev is None or g.mbase > ac.gens[prev].mbase:
            holder[g.bus] = k
    holders = set(holder.values())
    gens: list[dict[str, Any]] = []
    for k, g in enumerate(ac.gens):
        if g.status != 1 or g.bus not in bus_by:
            continue
        gname = f"g{g.bus}_{g.ident}".strip()
        uid = uid_for("generator", gname)
        if g.bus not in keep:
            out.repair("generator", uid, gname, "outside_island")
            continue
        out.units[uid] = (g.bus, g.ident)
        if g.rt or g.xt:
            out.repair(
                "generator",
                uid,
                gname,
                "not_modeled",
                f"step-up transformer RT {g.rt:g}, XT {g.xt:g} p.u. left out",
            )
        rec = {"uid": uid, "name": gname, "bus": g.bus, "pgen": g.pg}
        if k in holders:
            rec["v_set"] = bus_by[g.bus].vm
        else:
            rec["qgen"] = g.qg
        gens.append(rec)

    demands: list[dict[str, Any]] = []
    for ld in ac.loads:
        if ld.status != 1 or ld.bus not in bus_by:
            continue
        p, q = ld.pq(bus_by[ld.bus].vm or 1.0)
        # zero-P loads stay demands (Q only); the planning drops them
        prefix = "d" if p >= 0.0 else "inj"
        dname = f"{prefix}{ld.bus}_{ld.ident}".strip()
        kind = "demand" if p >= 0.0 else "generator"
        uid = uid_for(kind, dname)
        if ld.bus not in keep:
            out.repair(kind, uid, dname, "outside_island")
            continue
        if kind == "generator":
            # a negative load is a fixed injection in the planning: the
            # same generator here (P, Q fixed; no machine model)
            gens.append(
                {"uid": uid, "name": dname, "bus": ld.bus, "pgen": -p, "qgen": -q}
            )
            continue
        demands.append({"uid": uid, "name": dname, "bus": ld.bus, "p": p, "q": q})

    out.case = {
        "options": {"name": name, "s_base": s_sys, "f_base": ac.base_freq},
        "bus_array": buses,
        "line_array": kept_lines,
        "generator_array": gens,
        "demand_array": demands,
    }
    return out


_ARRAYS = {
    "bus": "bus_array",
    "line": "line_array",
    "generator": "generator_array",
    "demand": "demand_array",
}


def _note(item: dict[str, Any], text: str) -> None:
    old = item.get("description")
    item["description"] = f"{old}; {text}" if old else text


def apply_to_planning(planning: dict[str, Any], stab: StabCase) -> Counter[str]:
    """Apply the stability case's repairs to ``planning`` (in place).

    gtopt and gtopt-stability must see one network (integration plan
    D3): elements outside the simulated island leave the planning too,
    a floored branch gets the same ``x`` (``r = 0``), the slack bus is
    the planning's reference (``reference_theta``) and a demoted
    reference loses it.  Each change is written into the element's
    ``description``; the repairs list itself stays the record.  Planning
    elements left on a dropped bus are dropped as ``outside_island``
    repairs too.  Returns the counts per change.
    """
    sys_ = planning.setdefault("system", {})
    counts: Counter[str] = Counter()
    gone: dict[str, set[int]] = defaultdict(set)
    floors: dict[int, dict[str, Any]] = {
        ln["uid"]: ln for ln in stab.case.get("line_array", [])
    }
    by_uid = {
        k: {e["uid"]: e for e in sys_.get(a, []) if "uid" in e}
        for k, a in _ARRAYS.items()
    }
    for rec in stab.repairs:
        kind, elem, uid = rec["kind"], rec["element"], rec.get("uid")
        if uid is None:
            continue
        item = by_uid.get(elem, {}).get(uid)
        if kind == "outside_island":
            gone[elem].add(uid)
            counts[f"{elem} outside_island"] += item is not None
        elif kind == "z_floor" and item is not None:
            ln = floors[uid]
            item["resistance"], item["reactance"] = ln["r"], ln["x"]
            _note(item, f"repair z_floor: {rec.get('detail', '')}")
            counts["line z_floor"] += 1
        elif kind == "reference_demoted" and item is not None:
            item.pop("reference_theta", None)
            _note(item, "repair reference_demoted: one reference per island")
            counts["bus reference_demoted"] += 1
    for bus in stab.case.get("bus_array", []):
        item = by_uid["bus"].get(bus["uid"])
        if bus.get("type") == "slack" and item is not None:
            if "reference_theta" not in item:
                item["reference_theta"] = 0.0
                _note(item, "reference = the stability case's slack")
                counts["bus reference_set"] += 1
    dead = gone["bus"]
    for kind, array in _ARRAYS.items():
        kept = []
        for e in sys_.get(array, []):
            ends = [e.get(k) for k in ("bus", "bus_a", "bus_b") if k in e]
            if e.get("uid") in gone[kind]:
                continue
            if any(b in dead for b in ends):
                gone[kind].add(e["uid"])
                stab.repair(kind, e["uid"], e.get("name", ""), "outside_island")
                counts[f"{kind} outside_island"] += 1
                continue
            kept.append(e)
        if array in sys_:
            sys_[array] = kept
    return counts


def solved_voltages(ac: AcCase, stab: StabCase) -> dict[int, complex]:
    """The RAW's solved bus voltages (stars: ``VMSTAR∠ANSTAR``)."""
    v = {b.number: cmath.rect(b.vm, math.radians(b.va)) for b in ac.buses}
    v.update(stab.star_voltage)
    return {b["uid"]: v.get(b["uid"], 1.0 + 0j) for b in stab.case["bus_array"]}


def mismatch(case: dict[str, Any], v: dict[int, complex]) -> dict[int, complex]:
    """Bus power mismatch [MW + jMVAr] of ``case`` at voltages ``v``.

    The injections are the generators' ``pgen`` and, on buses without a
    voltage set-point, ``qgen``; slack buses report their P too.  Used to
    check a conversion against the RAW's solved load flow.
    """
    s = case["options"]["s_base"]
    inj: dict[int, complex] = defaultdict(complex)
    pv = {g["bus"] for g in case["generator_array"] if "v_set" in g}
    for g in case["generator_array"]:
        inj[g["bus"]] += complex(g["pgen"], 0.0 if "v_set" in g else g.get("qgen", 0.0))
    for d in case["demand_array"]:
        inj[d["bus"]] -= complex(d["p"], d["q"])
    calc: dict[int, complex] = defaultdict(complex)
    for b in case["bus_array"]:
        y = complex(b.get("g_shunt", 0.0), b.get("b_shunt", 0.0)) / s
        calc[b["uid"]] += abs(v[b["uid"]]) ** 2 * y.conjugate() * s
    for ln in case["line_array"]:
        a, b = ln["bus_a"], ln["bus_b"]
        ys = 1.0 / complex(ln["r"], ln["x"])
        bc = ln.get("b", 0.0)
        t = ln.get("tap", 1.0) * cmath.exp(1j * math.radians(ln.get("shift", 0.0)))
        ia = ((ys + 0.5j * bc) / abs(t) ** 2) * v[a] - ys / t.conjugate() * v[b]
        ib = (ys + 0.5j * bc) * v[b] - ys / t * v[a]
        calc[a] += v[a] * ia.conjugate() * s
        calc[b] += v[b] * ib.conjugate() * s
    out: dict[int, complex] = {}
    for b in case["bus_array"]:
        uid = b["uid"]
        d = calc[uid] - inj[uid]
        if b.get("type") == "slack":
            d = 0j
        elif uid in pv:
            d = complex(d.real, 0.0)
        out[uid] = d
    return out
