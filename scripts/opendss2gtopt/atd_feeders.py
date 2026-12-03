# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic MV + LV feeders of a Chilean área típica de distribución.

:func:`feeder_specs` splits an ATD (:class:`.atd_params.ATDParams`) into
K representative MV feeders; :func:`build_feeder` writes one of them as
an OpenDSS script (read back by :mod:`opendss2gtopt`) plus a manifest
with what the script cannot carry: the conductor class, section and km
of every section, the transformer groups, and the cost of the base
design.

Topology (radial, deterministic for a seed):

* ``grid`` (dense areas): a trunk along a street with equal laterals at
  every trunk node, like blocks of a street grid;
* ``tree`` (rural areas): a trunk with laterals and sub-laterals of
  exponentially distributed length hanging off random nodes.

Single-phase MV laterals (the ATD's single-phase km share) enter the
balanced equivalent with 3x the positive-sequence impedance and a third
of the rating (the phase-count scaling of :mod:`.network`).

Distribution transformers are lumped in groups of ``m`` identical units
along the MV sections (uniform per km); each group feeds an equivalent
LV network of two sections (half of the customers at the middle, half at
the end) whose impedance is that of one LV circuit divided by the ``m x
circuits`` parallel circuits it stands for.

Base design: every section has the smallest catalogue conductor whose
ampacity carries its downstream peak (grown by *growth*); every
transformer the smallest standard size that carries its group's local
peak.  The VAD study (:mod:`.atd_study`) offers heavier conductors and
transformer modules, capacitors and regulators on top of it.
"""

from __future__ import annotations

import math
import random
from dataclasses import asdict, dataclass, field
from typing import Any

from .atd_params import (
    CATALOGUE,
    ATDParams,
    conductor_amps,
    conductor_cost_km,
    conductor_r_x,
    fc_max_bt,
    transformer_cost,
)

#: Standard distribution-transformer sizes [kVA].
TX_SIZES_KVA = (5, 10, 15, 25, 30, 45, 75, 100, 150, 200, 300, 500, 630, 750, 1000)

#: LV voltage [kV, line-line].
LV_KV = 0.4

PF = 0.95


@dataclass
class FeederSpec:  # pylint: disable=too-many-instance-attributes
    """One representative MV feeder with its LV networks."""

    name: str
    kv: float
    km_mt: float
    mt_underground_share: float
    mt_3ph_share: float
    n_tx: float
    customers_bt: float
    kw_bt: float  # coincident kW at the LV input (all transformers)
    km_bt: float
    bt_underground_share: float
    customers_mv: float
    kw_mv: float  # coincident kW of the MV customers
    lv_peak_factor: float  # local LV peak / coincident LV demand
    layout: str = "tree"
    max_mv_sections: int = 60
    max_tx_groups: int = 30
    lv_circuits_per_tx: int = 2
    profile: list[float] = field(default_factory=list)
    weight: float = 1.0
    #: smallest transformer size [kVA] (``tx_sizing="data"``: the ATD's
    #: average installed size); 0 sizes every transformer to its peak
    tx_kva_min: float = 0.0


def daily_profile(lf_day: float, *, evening: float = 0.6) -> list[float]:
    """24 hourly multipliers (max 1) with daily load factor *lf_day*.

    A residential evening peak (20-21 h) plus a day plateau (13 h); the
    shape is compressed toward 1 until its mean is *lf_day* (ASSUMPTION:
    the reports give load factors, not hourly curves).
    """
    raw = []
    for h in range(24):
        t = h + 0.5
        ev = math.exp(-(((t - 20.5) / 2.2) ** 2))
        day = math.exp(-(((t - 13.0) / 4.0) ** 2))
        raw.append(0.25 + evening * ev + (1.0 - evening) * day)
    top = max(raw)
    shape = [v / top for v in raw]
    mean = sum(shape) / 24.0
    target = min(max(lf_day, mean), 0.999)
    # s' = 1 - a (1 - s) with mean(s') = target
    a = (1.0 - target) / max(1.0 - mean, 1e-9)
    return [round(1.0 - a * (1.0 - v), 6) for v in shape]


def feeder_specs(  # pylint: disable=too-many-arguments
    p: ATDParams,
    *,
    k: int = 3,
    spread: float = 0.5,
    feeder_mw: float = 6.0,
    max_mv_sections: int = 60,
    max_tx_groups: int = 30,
    peak_day_lf_uplift: float = 0.15,
    tx_sizing: str = "peak",
) -> list[FeederSpec]:
    """K representative feeders of ATD *p*, lengths spread
    ``1 -/+ spread`` around the mean feeder, equal weights.

    The number of feeders of the ATD is ``max(2 x primary substations,
    MT peak / feeder_mw)`` (ASSUMPTION; feeder counts are not public).
    Each feeder carries the same customers and kW per km of MT as the
    ATD, so the weights (feeders per representative) rebuild the ATD.
    *tx_sizing* ``"peak"`` sizes each transformer to its design peak;
    ``"data"`` keeps at least the ATD's average installed size (real
    fleets carry more kVA than the peak, see :mod:`.atd_bench`).
    """
    n_feeders = max(
        2.0 * p.primary_substations, math.ceil(p.kw_at / 1000.0 / feeder_mw)
    )
    factors = (
        [1.0]
        if k <= 1
        else [1.0 - spread + 2.0 * spread * i / (k - 1) for i in range(k)]
    )
    norm = sum(factors) / len(factors)
    factors = [f / norm for f in factors]
    per = 1.0 / n_feeders
    cust_per_tx = p.customers_per_tx
    lv_factor = (
        p.fc["bt_coinc_dx"] / fc_max_bt(p.fc, cust_per_tx) if cust_per_tx > 0 else 1.0
    )
    lf_day = min(0.95, p.lf_at + peak_day_lf_uplift)
    profile = daily_profile(lf_day)
    density = p.customers_per_km
    kw_mv = max(p.kw_at - p.kw_bt, 0.0)
    out: list[FeederSpec] = []
    for i, f in enumerate(factors):
        s = per * f
        out.append(
            FeederSpec(
                name=f"atd{p.atd}_f{i + 1}",
                kv=p.kv,
                km_mt=p.km_mt * s,
                mt_underground_share=p.mt_underground_share,
                mt_3ph_share=p.mt_3ph_share,
                n_tx=p.n_transformers * s,
                customers_bt=p.customers_bt * s,
                kw_bt=p.kw_bt * s,
                km_bt=p.km_bt * s,
                bt_underground_share=p.bt_underground_share,
                customers_mv=p.customers_at * s,
                kw_mv=kw_mv * s,
                lv_peak_factor=max(lv_factor, 1.0),
                layout="grid" if density > 40.0 else "tree",
                max_mv_sections=max_mv_sections,
                max_tx_groups=max_tx_groups,
                lv_circuits_per_tx=4 if density > 40.0 else 2,
                profile=profile,
                weight=n_feeders / len(factors),
                tx_kva_min=p.avg_tx_kva if tx_sizing == "data" else 0.0,
            )
        )
    return out


# --------------------------------------------------------------------------
# topology
# --------------------------------------------------------------------------
def _mv_tree(n: int, layout: str, rng: random.Random) -> tuple[list[int], list[bool]]:
    """Parent index of MV nodes 1..n (node 0 = source) and a trunk flag
    per section (section i ends at node i)."""
    parent = [-1]
    trunk = [False]
    if n <= 0:
        return parent, trunk
    if layout == "grid":
        n_trunk = max(1, round(math.sqrt(n)))
        lat_len = max(1, (n - n_trunk) // n_trunk)
        for i in range(1, n_trunk + 1):
            parent.append(i - 1)
            trunk.append(True)
        t = 1
        while len(parent) <= n:
            prev = t
            for _ in range(lat_len):
                if len(parent) > n:
                    break
                parent.append(prev)
                trunk.append(False)
                prev = len(parent) - 1
            t = t % n_trunk + 1
        return parent, trunk
    n_trunk = max(1, round(0.3 * n))
    for i in range(1, n_trunk + 1):
        parent.append(i - 1)
        trunk.append(True)
    while len(parent) <= n:
        # laterals hang off the trunk twice as often as off laterals
        if rng.random() < 2.0 / 3.0:
            prev = rng.randint(1, n_trunk)
        else:
            prev = rng.randint(1, len(parent) - 1)
        length = 1 + int(rng.expovariate(1.0 / 3.0))
        for _ in range(length):
            if len(parent) > n:
                break
            parent.append(prev)
            trunk.append(False)
            prev = len(parent) - 1
    return parent, trunk


def _children(parent: list[int]) -> list[list[int]]:
    ch: list[list[int]] = [[] for _ in parent]
    for i, p in enumerate(parent):
        if p >= 0:
            ch[p].append(i)
    return ch


def _depth_first(parent: list[int]) -> list[int]:
    ch = _children(parent)
    order: list[int] = []
    stack = [0]
    while stack:
        u = stack.pop()
        order.append(u)
        stack.extend(reversed(ch[u]))
    return order


def pick_conductor(cls: str, amps_needed: float) -> int:
    """Smallest catalogue section of *cls* whose ampacity covers
    *amps_needed* (the largest one when none does)."""
    sections = CATALOGUE[cls]["sections"]
    for s in sections:
        if conductor_amps(cls, s) >= amps_needed:
            return int(s)
    return int(sections[-1])


def pick_transformer(kva_needed: float) -> int:
    """Smallest standard transformer size covering *kva_needed*."""
    for s in TX_SIZES_KVA:
        if s >= kva_needed:
            return s
    return TX_SIZES_KVA[-1]


def next_section(cls: str, section: int, steps: int = 1) -> int | None:
    """Catalogue section *steps* sizes above *section*, or None."""
    sections = list(CATALOGUE[cls]["sections"])
    i = sections.index(section) + steps
    return int(sections[i]) if i < len(sections) else None


def lv_design(
    cls: str,
    kw_tx: float,
    km_tx: float,
    circuits: int,
    *,
    max_drop: float = 0.05,
) -> tuple[int, int]:
    """(conductor section, circuits) of the LV network of one transformer
    carrying *kw_tx* (design peak) over *km_tx* km of LV line: the
    smallest section that carries the current and keeps the voltage drop
    of the two-section equivalent (half the load mid-way, half at the
    end) within *max_drop* p.u.; circuits are added when even the largest
    section cannot."""
    tan = math.tan(math.acos(PF))
    largest = max(CATALOGUE[cls]["sections"])
    for n in range(circuits, circuits + 64):
        kw = kw_tx / n
        ell = km_tx / n
        sec = pick_conductor(cls, kw / (math.sqrt(3.0) * LV_KV * PF))
        while True:
            r, x = conductor_r_x(cls, sec)
            drop = 0.75 * kw * ell * (r + x * tan) / (LV_KV**2 * 1000.0)
            if drop <= max_drop:
                return sec, n
            nxt = next_section(cls, sec)
            if nxt is None:
                break
            sec = nxt
    return largest, circuits + 64


def _fmt(v: float) -> str:
    return f"{v:.6g}"


def build_feeder(  # pylint: disable=too-many-locals,too-many-statements
    spec: FeederSpec,
    costs: dict[str, Any],
    *,
    seed: int = 1,
    growth: float = 1.0,
    source_pu: float = 1.02,
    lv_max_drop: float = 0.05,
) -> tuple[str, dict[str, Any]]:
    """OpenDSS script and manifest of feeder *spec*.

    *costs* are the unit costs of :func:`.atd_params.unit_costs`; the
    base design is sized for the demand grown by *growth*; LV circuits
    keep the voltage drop within *lv_max_drop* (:func:`lv_design`).  The manifest
    lists every section (``sections``) and transformer group
    (``groups``) with its class, size, km / units and base cost [CLP].
    """
    rng = random.Random(seed)  # noqa: S311 (not cryptographic)
    n_sec = max(2, min(spec.max_mv_sections, math.ceil(spec.km_mt / 0.05)))
    parent, trunk = _mv_tree(n_sec, spec.layout, rng)
    km_sec = spec.km_mt / n_sec
    order = _depth_first(parent)
    # underground: the sections nearest the source (urban centre)
    n_ug = round(spec.mt_underground_share * n_sec)
    ug = set(order[1 : 1 + n_ug])
    # single-phase laterals: the farthest lateral sections
    n_1ph = round((1.0 - spec.mt_3ph_share) * n_sec)
    laterals = [i for i in reversed(order) if i > 0 and not trunk[i] and i not in ug]
    one_ph = set(laterals[:n_1ph])

    # transformer groups placed uniformly per km along the DFS order
    g_count = max(1, min(spec.max_tx_groups, math.ceil(spec.n_tx)))
    m = max(spec.n_tx, 1e-9) / g_count
    sec_nodes = order[1:]
    groups_at: dict[int, int] = {}
    for g in range(g_count):
        node = sec_nodes[
            min(len(sec_nodes) - 1, int((g + 0.5) * len(sec_nodes) / g_count))
        ]
        groups_at[node] = groups_at.get(node, 0) + 1
    n_groups = sum(groups_at.values())
    kw_group = spec.kw_bt / n_groups
    cust_group = spec.customers_bt / n_groups
    # MV customers at random MV nodes
    n_mvc = (
        max(1, min(len(sec_nodes), round(spec.customers_mv))) if spec.kw_mv > 0 else 0
    )
    mv_nodes = sorted(rng.sample(sec_nodes, n_mvc)) if n_mvc else []
    kw_mvc = spec.kw_mv / n_mvc if n_mvc else 0.0

    # downstream coincident peak [kW] of every MV node
    load = [0.0] * len(parent)
    for node, cnt in groups_at.items():
        load[node] += cnt * kw_group
    for node in mv_nodes:
        load[node] += kw_mvc
    down = list(load)
    for i in reversed(order):
        if parent[i] >= 0:
            down[parent[i]] += down[i]

    lines: list[str] = [
        "Clear",
        f"New Circuit.{spec.name} basekv={_fmt(spec.kv)} pu={_fmt(source_pu)} "
        "MVAsc3=250 MVAsc1=200",
        "New Loadshape.day npts=24 interval=1 mult=("
        + " ".join(_fmt(v) for v in spec.profile)
        + ")",
    ]
    manifest: dict[str, Any] = {
        "spec": asdict(spec),
        "growth": growth,
        "sections": {},
        "groups": {},
        "mv_buses": [],
        "lv_buses": [],
    }
    codes: dict[tuple[str, int, float], str] = {}

    def linecode(cls: str, section: int, zmult: float, amps: float) -> str:
        key = (cls, section, round(zmult, 9))
        if key not in codes:
            name = f"{cls.lower().replace('-', '')}_{section}_{len(codes)}"
            r, x = conductor_r_x(cls, section)
            codes[key] = name
            lines.append(
                f"New LineCode.{name} nphases=3 r1={_fmt(r * zmult)} x1={_fmt(x * zmult)} "
                f"r0={_fmt(3 * r * zmult)} x0={_fmt(3 * x * zmult)} c1=0 c0=0 units=km "
                f"normamps={_fmt(amps)}"
            )
        return codes[key]

    vll = spec.kv
    bus = ["sourcebus"] + [f"m{i}" for i in range(1, len(parent))]
    manifest["mv_buses"] = list(bus)
    for i in order[1:]:
        cls = "MT-S" if i in ug else "MT-A"
        phase_mult = 3.0 if i in one_ph else 1.0
        amps = growth * down[i] / (math.sqrt(3.0) * vll * PF) * phase_mult
        sec = pick_conductor(cls, amps)
        amp_rating = conductor_amps(cls, sec) / phase_mult
        code = linecode(cls, sec, phase_mult, amp_rating)
        name = f"s{i}"
        lines.append(
            f"New Line.{name} bus1={bus[parent[i]]} bus2={bus[i]} linecode={code} "
            f"length={_fmt(km_sec)} units=km"
        )
        civil = costs.get(f"{cls}_civil_per_km", 0.0) + costs.get(
            "MT_equipment_per_km", 0.0
        )
        wires = 1.0 / 3.0 if i in one_ph else 1.0
        manifest["sections"][name] = {
            "cls": cls,
            "section": sec,
            "km": km_sec,
            "units": 1.0,
            "phase_mult": phase_mult,
            "trunk": trunk[i],
            "civil_clp": civil * km_sec * (0.7 if i in one_ph else 1.0),
            "conductor_clp": conductor_cost_km(costs, cls, sec) * km_sec * wires,
            "wires": wires,
        }
    # MV customers
    for j, node in enumerate(mv_nodes):
        lines.append(
            f"New Load.mvc{j} bus1={bus[node]} phases=3 kV={_fmt(vll)} "
            f"kW={_fmt(kw_mvc)} pf={PF} model=1 daily=day"
        )
    # transformer groups and their LV networks
    km_lv_tx = spec.km_bt / max(spec.n_tx, 1e-9)  # LV km per transformer
    circ = spec.lv_circuits_per_tx
    n_ug_g = round(spec.bt_underground_share * n_groups)
    g = 0
    for node in order[1:]:
        for _ in range(groups_at.get(node, 0)):
            g += 1
            lv_cls = "BT-S" if g <= n_ug_g else "BT-A"
            kva_local = growth * spec.lv_peak_factor * kw_group / m / PF
            size = pick_transformer(max(kva_local, spec.tx_kva_min))
            lv_sec, ncirc = lv_design(
                lv_cls,
                growth * spec.lv_peak_factor * kw_group / m,
                km_lv_tx,
                circ,
                max_drop=lv_max_drop,
            )
            par = m * ncirc
            ell = km_lv_tx / ncirc
            code = linecode(
                lv_cls, lv_sec, 1.0 / par, conductor_amps(lv_cls, lv_sec) * par
            )
            t = f"t{g}"
            lv0, lv1, lv2 = f"{t}_lv", f"{t}_lv1", f"{t}_lv2"
            kva_eq = size * m
            lines.append(
                f"New Transformer.{t} phases=3 windings=2 buses=({bus[node]}, {lv0}) "
                f"conns=(delta, wye) kVs=({_fmt(vll)}, {LV_KV}) "
                f"kVAs=({_fmt(kva_eq)}, {_fmt(kva_eq)}) XHL=4 %R=1"
            )
            for a, b, nm in ((lv0, lv1, f"{t}_a"), (lv1, lv2, f"{t}_b")):
                lines.append(
                    f"New Line.{nm} bus1={a} bus2={b} linecode={code} "
                    f"length={_fmt(ell / 2.0)} units=km"
                )
                civil = costs.get(f"{lv_cls}_civil_per_km", 0.0)
                manifest["sections"][nm] = {
                    "cls": lv_cls,
                    "section": lv_sec,
                    "km": ell / 2.0,
                    "units": par,
                    "phase_mult": 1.0,
                    "trunk": False,
                    "civil_clp": civil * (ell / 2.0) * par,
                    "conductor_clp": conductor_cost_km(costs, lv_cls, lv_sec)
                    * (ell / 2.0)
                    * par,
                    "wires": 1.0,
                }
            for bb, nm in ((lv1, f"{t}_l1"), (lv2, f"{t}_l2")):
                lines.append(
                    f"New Load.{nm} bus1={bb} phases=3 kV={LV_KV} "
                    f"kW={_fmt(kw_group / 2.0)} pf={PF} model=1 daily=day"
                )
            manifest["groups"][t] = {
                "node": bus[node],
                "units": m,
                "kva": size,
                "lv_cls": lv_cls,
                "customers": cust_group,
                "kw": kw_group,
                "cost_clp": transformer_cost(costs, size, 3 if size >= 45 else 1) * m,
            }
            manifest["lv_buses"] += [lv0, lv1, lv2]
    lines += [
        f"Set VoltageBases=[{_fmt(vll)}, {LV_KV}]",
        "CalcVoltageBases",
        "Solve",
    ]
    manifest["base_vnr_clp"] = base_vnr(manifest)
    return "\n".join(lines) + "\n", manifest


def base_vnr(manifest: dict[str, Any]) -> dict[str, float]:
    """VNR [CLP] of the base design by component."""
    out = {"MT-A": 0.0, "MT-S": 0.0, "BT-A": 0.0, "BT-S": 0.0, "SD": 0.0}
    for s in manifest["sections"].values():
        out[s["cls"]] += s["civil_clp"] + s["conductor_clp"]
    for g in manifest["groups"].values():
        out["SD"] += g["cost_clp"]
    out["total"] = sum(out.values())
    return out
