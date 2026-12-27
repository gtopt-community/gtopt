# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Decomposed VAD study: feeders apart, then the substation upstream.

The Chilean VAD *empresa modelo* sizes every MV feeder and the HV/MV
substations that feed them.  One LP/MIP with every feeder and the
substation (:func:`build_monolithic`) is exact but grows with the sum of
the feeders; this module builds the pieces of the decomposed study:

* **Feeder head equivalent** (:func:`build_feeder_case`): one feeder
  alone, its head bus fed from an ideal source ``head_src`` held at the
  OLTC set point (``head_pu``) through a lossless link line
  ``head_link``.  The source either sells energy at a price
  (:func:`set_priced`, the price-directed pass) or caps the head import
  per block (:func:`set_capped`, the Benders subproblem).
* **Upstream case** (:func:`build_upstream`): the HV grid, a
  subtransmission line, the HV/MV transformer (expansion modules) and
  one *feeder equivalent* per feeder at the MV bus -- fixed P/Q
  profiles, plus (Benders) a free head-import adjustment priced by the
  feeder's value-function cuts.

gtopt generators never produce below zero (``pmin`` is clamped at 0),
so a head import is ``P_t >= 0`` and the head source cannot export.

Voltage levels: the IEEE feeders have different MV levels (IEEE 123
4.16 kV, IEEE 34 24.9 kV, the synthetic feeders 12.47 kV).  Every
feeder is **re-based** to the common MV level ``mv_kv`` of the
substation: all its bus and line kV are multiplied by
``k = mv_kv / head_kv`` and its ohms by ``k^2`` -- the per-unit network
(voltage drops, losses as a share of the flow, tap ratios) is unchanged,
only the kV label moves.  A feeder's own substation transformer (IEEE
34 ``SubXF`` 69/24.9 kV) is stripped: the shared upstream transformer
replaces it.  The algorithms live in :mod:`opendss2gtopt.vad_decomp_run`.
"""

from __future__ import annotations

import copy
import math
from dataclasses import dataclass
from typing import Any

from .convert import EXPORT_DEMAND, build_planning
from .expansion import add_vad_candidates, crf, item, load_vad_params
from .network import Network
from .vad_time import DEFAULT_DAYS, TIME_MODES, TypicalDay, expand_time, year_levels

BIG = 1.0e4
HEAD_SRC = "head_src"
HEAD_EXPORT = "head_export"
HEAD_LINK = "head_link"
SOURCE = "source"

# Illustrative 24 h load shapes, peak-normalised (hour 0 = 00:00-01:00).
# They are ASSUMPTIONS that give the feeders a load diversity (the IEEE
# test feeders carry no daily LoadShape): a residential evening peak, a
# commercial office-hours plateau, a rural/irrigation midday peak and a
# flat (industrial) shape.  Not measured Chilean data.
LOAD_SHAPES: dict[str, tuple[float, ...]] = {
    "flat": (1.0,) * 24,
    "residential": (
        0.50,
        0.45,
        0.42,
        0.41,
        0.42,
        0.48,
        0.58,
        0.68,
        0.70,
        0.66,
        0.63,
        0.62,
        0.62,
        0.60,
        0.60,
        0.62,
        0.68,
        0.78,
        0.90,
        0.98,
        1.00,
        0.95,
        0.80,
        0.62,
    ),
    "commercial": (
        0.35,
        0.33,
        0.32,
        0.32,
        0.33,
        0.38,
        0.50,
        0.68,
        0.85,
        0.95,
        0.99,
        1.00,
        0.98,
        0.99,
        1.00,
        0.97,
        0.92,
        0.82,
        0.68,
        0.58,
        0.50,
        0.45,
        0.40,
        0.37,
    ),
    "rural": (
        0.55,
        0.52,
        0.50,
        0.50,
        0.52,
        0.58,
        0.66,
        0.75,
        0.84,
        0.92,
        0.97,
        1.00,
        1.00,
        0.98,
        0.95,
        0.90,
        0.85,
        0.82,
        0.84,
        0.88,
        0.86,
        0.78,
        0.68,
        0.60,
    ),
}


@dataclass
class DecompOptions:
    """Study options shared by the feeders and the upstream case."""

    growth: float = 1.6
    band: float = 0.06
    head_pu: float = 1.03
    mv_kv: float | None = 13.2
    hv_kv: float = 66.0
    hv_pu: float = 1.05  # HV grid voltage behind the subtransmission line
    integer: bool = False
    params: dict[str, Any] | None = None
    strip_substation: bool = True
    energy_price: float | None = None  # USD/MWh at HV; None = PNP
    bess_usd_kwh: float = 400.0
    # HV/MV transformer (one bank, OLTC): existing MVA, expansion module.
    # Time representation (vad_time): peak day, typical days, years.
    time_mode: str = "peak"
    days: tuple[TypicalDay, ...] = DEFAULT_DAYS
    years: int = 4
    growth_rate: float | None = None
    sub_capacity_mva: float = 16.0
    sub_module_mva: float = 16.0
    sub_modules: int = 3
    sub_z_pu: float = 0.10
    sub_xr: float = 20.0
    tap_min: float = 0.90
    tap_max: float = 1.10
    # Subtransmission line grid -> substation (fixed rating).
    subtx_km: float = 15.0
    subtx_r_ohm_km: float = 0.17
    subtx_x_ohm_km: float = 0.40
    subtx_mva: float = 80.0
    # Signed head (off by default): the head may export (P < 0) through
    # a sink at ``head_src``; the master's head adjustment may go below 0.
    signed_head: bool = False
    # Cut rows of the Benders master: "accumulator" (one running-sum row
    # per block, any stage layout) or "compact" (one stage-scope row per
    # cut with per-block coefficient profiles; single-stage cases).
    cut_form: str = "accumulator"

    def vad_params(self) -> dict[str, Any]:
        """The VAD parameter set (``data/vad_params.json`` by default)."""
        if self.params is None:
            self.params = load_vad_params()
        return self.params

    def price(self) -> float:
        """HV energy price [USD/MWh] (PNP unless overridden)."""
        if self.energy_price is not None:
            return float(self.energy_price)
        return float(self.vad_params()["loss_energy_price_usd_mwh"])


@dataclass
class FeederSpec:
    """One feeder of the study: a tag, its network and a load shape."""

    tag: str
    net: Network
    shape: str = "flat"


@dataclass
class FeederCase:
    """A feeder planning with the head equivalent and its handles."""

    tag: str
    planning: dict[str, Any]
    head_bus: str
    src_bus_uid: int
    src_gen_uid: int
    link_uid: int
    head_kv: float
    #: uid of the ``head_export`` sink (signed head), else None
    export_uid: int | None = None

    @property
    def nblocks(self) -> int:
        """Number of blocks of the case."""
        return len(self.planning["simulation"]["block_array"])


@dataclass
class HeadProfile:
    """A feeder seen from the MV bus: head import P, Q per block."""

    tag: str
    p: list[float]
    q: list[float]


@dataclass
class Cut:
    """``alpha >= value + sum_t slope_t (P_t - p_t)`` (USD, MW)."""

    value: float
    p: list[float]
    slope: list[float]


def _by_name(arr: list[dict[str, Any]], name: str) -> dict[str, Any]:
    for el in arr:
        if str(el["name"]) == name:
            return el
    raise KeyError(name)


def _next_uid(arr: list[dict[str, Any]]) -> int:
    return max((int(e["uid"]) for e in arr), default=0) + 1


def _strip_substation(planning: dict[str, Any]) -> None:
    """Drop a plain transformer between the source bus and the feeder.

    Applies when the slack bus has exactly one branch and it is a
    transformer without an optimised tap (a regulator stays: it is part
    of the feeder).  The other side becomes the slack; the source
    generator and its export sink move there.
    """
    system = planning["system"]
    buses = system["bus_array"]
    slack = buses[0]
    sname = str(slack["name"])
    inc = [
        ln
        for ln in system["line_array"]
        if sname in (str(ln["bus_a"]), str(ln["bus_b"]))
    ]
    if len(inc) != 1:
        return
    ln = inc[0]
    if ln.get("type") != "transformer" or "tap_ratio_min" in ln:
        return
    other = str(ln["bus_b"]) if str(ln["bus_a"]) == sname else str(ln["bus_a"])
    # The substation's export sink (the converter's ``source_export``)
    # belongs to the source: it moves with the generator.  Any other
    # demand or battery on the slack keeps the transformer.
    sinks = [
        d
        for d in system.get("demand_array", [])
        if str(d.get("bus")) == sname and d.get("name") == EXPORT_DEMAND
    ]
    if any(
        str(e.get("bus")) == sname and e not in sinks
        for k in ("demand_array", "battery_array")
        for e in system.get(k, [])
    ):
        return
    gens = [g for g in system["generator_array"] if str(g["bus"]) == sname]
    if len(gens) != 1:
        return
    system["line_array"].remove(ln)
    head = _by_name(buses, other)
    buses.remove(head)
    buses[0] = head
    for key in ("vmin_pu", "vmax_pu"):
        head.pop(key, None)
    head["reference_theta"] = 0.0
    head["reference_voltage"] = slack.get("reference_voltage", 1.0)
    gens[0]["bus"] = other
    for d in sinks:
        d["bus"] = other


def rebase(planning: dict[str, Any], k: float) -> None:
    """Scale every kV by *k* and every ohm by *k^2* (per unit unchanged)."""
    if abs(k - 1.0) < 1e-12:
        return
    system = planning["system"]
    for b in system["bus_array"]:
        if "voltage" in b:
            b["voltage"] = round(float(b["voltage"]) * k, 9)
    for ln in system["line_array"]:
        ln["voltage"] = round(float(ln["voltage"]) * k, 9)
        for key in ("resistance", "reactance"):
            if key in ln:
                ln[key] = float(ln[key]) * k * k


def apply_shape(
    planning: dict[str, Any], shape: str, net: Network | None = None
) -> None:
    """Multiply the demand ``lmax`` rows by the 24 h class load shape.

    Loads that carry their own OpenDSS ``daily`` LoadShape in *net* keep
    it (the class shape applies to the others).
    """
    if shape not in LOAD_SHAPES:
        raise KeyError(
            f"unknown load shape '{shape}' (known: {', '.join(LOAD_SHAPES)})"
        )
    mult = LOAD_SHAPES[shape]
    nb = len(planning["simulation"]["block_array"])
    if nb != len(mult):
        raise ValueError(f"load shape needs 24 blocks, the case has {nb}")
    shaped = set()
    if net is not None:
        shaped = {
            ld.name for ld in net.loads if ld.extra.get("shape", "") in net.loadshapes
        }
    for d in planning["system"]["demand_array"]:
        if str(d["name"]) in shaped:
            continue
        d["lmax"] = [[round(v * m, 9) for v, m in zip(row, mult)] for row in d["lmax"]]


def build_feeder_case(spec: FeederSpec, opt: DecompOptions) -> FeederCase:
    """The VAD case of one feeder behind its head equivalent."""
    pl = prepare_planning(spec, opt, strip_substation=opt.strip_substation)
    return attach_head(spec.tag, pl, opt, rebase_kv=opt.mv_kv)


def prepare_planning(
    spec: FeederSpec,
    opt: DecompOptions,
    *,
    strip_substation: bool = False,
    source_impedance: bool = False,
) -> dict[str, Any]:
    """LinDistFlow VAD planning of a network: candidates, shape, time grid."""
    pl = build_planning(
        spec.net,
        name=spec.tag,
        network_model="lindistflow",
        time_mode="daily",
        vmin=1.0 - opt.band,
        vmax=1.0 + opt.band,
        source_impedance=source_impedance,
        export_sink=True,  # surplus DER leaves through the substation
    )
    if strip_substation:
        _strip_substation(pl)
    if opt.time_mode not in TIME_MODES:
        raise ValueError(f"unknown time mode '{opt.time_mode}'")
    multi = opt.time_mode == "multiyear"
    add_vad_candidates(
        pl,
        spec.net,
        params=opt.vad_params(),
        growth=1.0 if multi else opt.growth,
        voltage_band=opt.band,
        integer=opt.integer,
        bess_usd_kwh=opt.bess_usd_kwh,
    )
    apply_shape(pl, spec.shape, spec.net)
    if opt.time_mode != "peak":
        levels = year_levels(opt.years, opt.growth, opt.growth_rate) if multi else [1.0]
        expand_time(pl, opt.days, levels=levels, cls=spec.shape)
    return pl


def attach_head(
    tag: str,
    pl: dict[str, Any],
    opt: DecompOptions,
    *,
    rebase_kv: float | None = None,
) -> FeederCase:
    """Put the head equivalent on a radial feeder planning (in place).

    The first bus of *pl* is the head; a ``source`` generator must sit on
    it.  Adds ``head_src`` (the slack at ``head_pu``) and the lossless
    ``head_link``; with *rebase_kv* re-bases the feeder to that kV.
    """
    system = pl["system"]
    buses = system["bus_array"]
    head = buses[0]
    head_kv = float(head["voltage"])
    for key in ("reference_theta", "reference_voltage", "vmin_pu", "vmax_pu"):
        head.pop(key, None)
    src_uid = _next_uid(buses)
    buses.insert(
        0,
        {
            "uid": src_uid,
            "name": HEAD_SRC,
            "voltage": head_kv,
            "reference_theta": 0.0,
            "reference_voltage": opt.head_pu,
        },
    )
    src = _by_name(system["generator_array"], SOURCE)
    src["bus"] = HEAD_SRC
    src["gcost"] = opt.price()
    link_uid = _next_uid(system["line_array"])
    system["line_array"].insert(
        0,
        {
            "uid": link_uid,
            "name": HEAD_LINK,
            "bus_a": HEAD_SRC,
            "bus_b": str(head["name"]),
            "voltage": head_kv,
            "resistance": 0.0,
            "reactance": 1e-6,
        },
    )
    kv = head_kv
    if rebase_kv is not None:
        rebase(pl, rebase_kv / head_kv)
        kv = rebase_kv
    export_uid = None
    if opt.signed_head:
        dems = system.setdefault("demand_array", [])
        export_uid = _next_uid(dems)
        dems.append(
            {
                "uid": export_uid,
                "name": HEAD_EXPORT,
                "bus": HEAD_SRC,
                "lmin": 0.0,
                "lmax": BIG,
                "sink_price": opt.price(),
            }
        )
    return FeederCase(
        tag=tag,
        planning=pl,
        head_bus=str(head["name"]),
        src_bus_uid=src_uid,
        src_gen_uid=int(src["uid"]),
        link_uid=link_uid,
        head_kv=kv,
        export_uid=export_uid,
    )


def stage_rows(planning: dict[str, Any], values: list[float]) -> list[list[float]]:
    """A per-block profile (all blocks) as ``[stage][block]`` rows."""
    nb = len(planning["simulation"]["block_array"])
    if len(values) != nb:
        raise ValueError(f"profile has {len(values)} values, the case {nb} blocks")
    rows = []
    for st in planning["simulation"]["stage_array"]:
        f, n = int(st["first_block"]), int(st["count_block"])
        rows.append([round(float(v), 9) for v in values[f : f + n]])
    return rows


def set_priced(case: FeederCase, price: float | list[float]) -> dict[str, Any]:
    """Copy of the feeder planning whose head buys energy at *price*."""
    pl = copy.deepcopy(case.planning)
    src = _by_name(pl["system"]["generator_array"], SOURCE)
    src["pmin"] = 0.0
    src["pmax"] = BIG
    if isinstance(price, list):
        src["gcost"] = stage_rows(pl, price)
    else:
        src["gcost"] = float(price)
    if case.export_uid is not None:  # exports sold at the same price
        ex = _by_name(pl["system"]["demand_array"], HEAD_EXPORT)
        ex["sink_price"] = src["gcost"]
    return pl


HEAD_DEFICIT = "head_deficit"


def set_capped(
    case: FeederCase, cap: list[float], deficit_cost: float | None = None
) -> dict[str, Any]:
    """Copy of the feeder planning whose head import is capped per block.

    Energy is free at the head (the upstream master pays for it), so the
    objective is the feeder value function ``V(cap)``: capex annuities,
    COyM and unserved energy.  The head does not export (gtopt
    generators have ``generation >= 0``).
    A ``head_deficit`` generator at the head priced at *deficit_cost*
    (default: the case's ``demand_fail_cost``) supplies any shortfall,
    so every cap is feasible (complete recourse: a cap below what the
    feeder can export costs the outage price, like shedding load).
    """
    pl = copy.deepcopy(case.planning)
    src = _by_name(pl["system"]["generator_array"], SOURCE)
    src["gcost"] = 0.0
    src["pmin"] = 0.0
    if case.export_uid is not None:
        # signed cap: import <= cap; a negative cap is an export of at
        # least -cap (the sink takes any export, free)
        src["pmax"] = stage_rows(pl, [max(float(c), 0.0) for c in cap])
        ex = _by_name(pl["system"]["demand_array"], HEAD_EXPORT)
        ex["lmin"] = stage_rows(pl, [max(-float(c), 0.0) for c in cap])
        ex["sink_price"] = 0.0
    elif any(float(c) < 0.0 for c in cap):
        raise ValueError(f"feeder '{case.tag}': negative cap needs signed_head")
    else:
        src["pmax"] = stage_rows(pl, cap)
    gens = pl["system"]["generator_array"]
    mo = pl["options"]["model_options"]
    gens.append(
        {
            "uid": _next_uid(gens),
            "name": HEAD_DEFICIT,
            "bus": HEAD_SRC,
            "pmin": 0.0,
            "pmax": BIG,
            "gcost": float(
                deficit_cost if deficit_cost is not None else mo["demand_fail_cost"]
            ),
        }
    )
    return pl


def set_head_voltage(planning: dict[str, Any], head_pu: float) -> None:
    """Move the head set point (``head_src`` reference voltage) in place."""
    _by_name(planning["system"]["bus_array"], HEAD_SRC)["reference_voltage"] = head_pu


# ── upstream ────────────────────────────────────────────────────────────

UP_GRID = "grid"
UP_HV = "sub_hv"
UP_MV = "sub_mv"
UP_TR = "sub_tr"
UP_SUBTX = "subtx"
UP_SRC = "grid_src"


def _econ(opt: DecompOptions, per_unit: float, life: float) -> dict[str, Any]:
    coym = float(opt.vad_params()["coym_pct"])
    return {
        "overnight_capcost": round(per_unit, 6),
        "economic_life": life,
        "fixed_om_cost": round(coym * per_unit, 6),
    }


def transformer_day_cost(opt: DecompOptions) -> float:
    """Daily annuity + COyM of 1 MVA of substation [USD/MVA-day]."""
    p = opt.vad_params()
    capex = item(p, "hv_mv_substation_package_per_mva")
    life = float(p["lives"]["electromechanical_equipment_yr"])
    return capex * (crf(float(p["annuity_rate"]), life) + float(p["coym_pct"])) / 365.0


def _pf_signed(p: float, q: float) -> float | None:
    s = math.hypot(p, q)
    if s <= 0.0 or abs(q) <= 1e-9 * max(1.0, s):
        return None
    return round(math.copysign(abs(p) / s, q), 12)


@dataclass
class UpstreamNet:
    """The upstream network the feeder equivalents attach to.

    *system* is a gtopt ``system`` (buses, lines with their expansion
    candidates, the grid sources) -- the single substation of
    :func:`substation_net`, or a **meshed MV+HV network** read from a
    gtopt JSON / OpenDSS file (:mod:`opendss2gtopt.vad_layers`).  Each
    decomposed feeder hangs from ``attach[tag]`` (``default_bus`` when
    absent).  *model* is the upstream network model: ``"kirchhoff"``
    (DC power flow with angles; the head Q is ignored) or
    ``"lindistflow"`` (V^2 and Q; on a mesh it needs the loop rows of
    the LinDistFlow-mesh option, without them the loop KVL is relaxed).
    With *fix_head_voltage* (LinDistFlow only) every attachment bus is
    held at ``head_pu``, the set point the feeder subproblems assume.
    """

    system: dict[str, Any]
    attach: dict[str, str]
    default_bus: str = UP_MV
    model: str = "lindistflow"
    fix_head_voltage: bool = True
    model_options: dict[str, Any] | None = None

    def bus_of(self, tag: str) -> str:
        """The upstream bus feeder *tag* is attached to."""
        return self.attach.get(tag, self.default_bus)


UPSTREAM_MODELS = ("kirchhoff", "lindistflow")


def substation_net(opt: DecompOptions) -> UpstreamNet:
    """The default upstream: HV grid, subtransmission line, one HV/MV bank.

    Every feeder attaches to the MV bus ``sub_mv``; the transformer has
    an OLTC (``tap_min..tap_max``) and expansion modules.
    """
    mv = opt.mv_kv if opt.mv_kv is not None else 13.2
    p = opt.vad_params()
    z_ohm = opt.sub_z_pu * mv * mv / opt.sub_capacity_mva
    r_ohm = z_ohm / math.sqrt(1.0 + opt.sub_xr**2)
    tr: dict[str, Any] = {
        "uid": 2,
        "name": UP_TR,
        "bus_a": UP_HV,
        "bus_b": UP_MV,
        "voltage": mv,
        "resistance": round(r_ohm, 9),
        "reactance": round(r_ohm * opt.sub_xr, 9),
        "type": "transformer",
        "tap_ratio_min": opt.tap_min,
        "tap_ratio_max": opt.tap_max,
        "capacity": opt.sub_capacity_mva,
        "expcap": opt.sub_module_mva,
        "expmod": opt.sub_modules,
        **_econ(
            opt,
            item(p, "hv_mv_substation_package_per_mva"),
            float(p["lives"]["electromechanical_equipment_yr"]),
        ),
    }
    if opt.integer:
        tr["integer_expmod"] = True
    system: dict[str, Any] = {
        "name": "vad_upstream",
        "bus_array": [
            {
                "uid": 1,
                "name": UP_GRID,
                "voltage": opt.hv_kv,
                "reference_theta": 0.0,
                "reference_voltage": opt.hv_pu,
            },
            {
                "uid": 2,
                "name": UP_HV,
                "voltage": opt.hv_kv,
                "vmin_pu": 0.9,
                "vmax_pu": 1.1,
            },
            {"uid": 3, "name": UP_MV, "voltage": mv},
        ],
        "generator_array": [
            {
                "uid": 1,
                "name": UP_SRC,
                "bus": UP_GRID,
                "pmin": -BIG,
                "pmax": BIG,
                "qmin": -BIG,
                "qmax": BIG,
                "gcost": opt.price(),
                "type": "import",
            }
        ],
        "demand_array": [],
        "line_array": [
            {
                "uid": 1,
                "name": UP_SUBTX,
                "bus_a": UP_GRID,
                "bus_b": UP_HV,
                "voltage": opt.hv_kv,
                "resistance": round(opt.subtx_km * opt.subtx_r_ohm_km, 9),
                "reactance": round(opt.subtx_km * opt.subtx_x_ohm_km, 9),
                "tmax_ab": opt.subtx_mva,
                "tmax_ba": opt.subtx_mva,
            },
            tr,
        ],
    }
    return UpstreamNet(system=system, attach={})


def upstream_model_options(
    net: UpstreamNet, template: dict[str, Any]
) -> dict[str, Any]:
    """Model options of the upstream case (feeder options, network model)."""
    mo = copy.deepcopy(template["options"]["model_options"])
    if net.model_options:
        mo.update(copy.deepcopy(net.model_options))
    if net.model not in UPSTREAM_MODELS:
        raise ValueError(f"unknown upstream model '{net.model}'")
    if net.model == "kirchhoff":
        mo.pop("network_model", None)
        mo["use_kirchhoff"] = True
    else:
        mo["network_model"] = "lindistflow"
    return mo


def build_upstream(
    opt: DecompOptions,
    template: dict[str, Any],
    heads: list[HeadProfile],
    *,
    cuts: dict[str, list[Cut]] | None = None,
    trust: dict[str, list[float]] | None = None,
    net: UpstreamNet | None = None,
) -> dict[str, Any]:
    """The upstream case with one equivalent per feeder at its bus.

    *template* is any feeder planning (time grid, options).  *net* is
    the upstream network (default :func:`substation_net`).  Each head is
    a fixed P/Q withdrawal per block at ``net.bus_of(tag)``: forced
    Demands, one per distinct power factor (rounded to 1e-4), each
    carrying the blocks of that power factor, so P and Q are exact per
    block up to the rounding.  With *cuts* the master also gets, per
    feeder, a head-import adjustment and the value-function variable
    ``alpha_<tag>`` bounded by the cuts (:func:`_add_master`); *trust*
    caps the adjustment per block (box trust region).
    """
    net = net if net is not None else substation_net(opt)
    nb = len(template["simulation"]["block_array"])
    system = copy.deepcopy(net.system)
    system.setdefault("demand_array", [])
    if net.model == "lindistflow" and net.fix_head_voltage:
        heads_at = {net.bus_of(h.tag) for h in heads} | set(net.attach.values())
        if not net.attach:
            heads_at.add(net.default_bus)
        for b in system["bus_array"]:
            if b["name"] in heads_at:
                b["vmin_pu"] = b["vmax_pu"] = opt.head_pu
    dems = system["demand_array"]
    for h in heads:
        if len(h.p) != nb or len(h.q) != nb:
            raise ValueError(f"head profile '{h.tag}' has the wrong length")
        exports = [max(-float(v), 0.0) for v in h.p]
        if any(v > 1e-9 for v in exports):
            if not opt.signed_head:
                t = next(i for i, v in enumerate(exports) if v > 1e-9)
                raise ValueError(f"head '{h.tag}' block {t + 1}: P {h.p[t]} < 0")
            gens = system.setdefault("generator_array", [])
            gens.append(  # the feeder's export: a fixed injection
                {
                    "uid": _next_uid(gens),
                    "name": f"{h.tag}_export",
                    "bus": net.bus_of(h.tag),
                    "pmin": stage_rows(template, exports),
                    "pmax": stage_rows(template, exports),
                    "gcost": 0.0,
                }
            )
        groups: dict[float | None, list[float]] = {}
        for t in range(nb):
            pt, qt = float(h.p[t]), float(h.q[t])
            if pt <= 1e-9:
                continue
            pf = _pf_signed(pt, qt)
            key = None if pf is None else round(pf, 4)
            groups.setdefault(key, [0.0] * nb)[t] = round(pt, 9)
        for gi, (pf, row) in enumerate(
            sorted(groups.items(), key=lambda kv: str(kv[0]))
        ):
            d: dict[str, Any] = {
                "uid": _next_uid(dems),
                "name": f"{h.tag}_eq{gi + 1}",
                "bus": net.bus_of(h.tag),
                "lmax": stage_rows(template, row),
                "forced": True,
            }
            if pf is not None:
                d["power_factor"] = pf
            dems.append(d)
    if cuts is not None:
        _add_master(
            system,
            template,
            heads,
            cuts,
            trust,
            net,
            signed=opt.signed_head,
            cut_form=opt.cut_form,
        )
    options = copy.deepcopy(template["options"])
    options["model_options"] = upstream_model_options(net, template)
    options["output_format"] = "csv"
    options["output_compression"] = "uncompressed"
    simulation = copy.deepcopy(template["simulation"])
    if cuts is not None:
        # the cut accumulators need prev() = previous block
        for st in simulation["stage_array"]:
            st["chronological"] = True
    return {"options": options, "simulation": simulation, "system": system}


def dn_name(tag: str) -> str:
    """Generator lowering the head import of feeder *tag* (``P -= g``)."""
    return f"{tag}_dn"


def up_name(tag: str) -> str:
    """Demand raising the head import of feeder *tag* (``P += load``)."""
    return f"{tag}_up"


def alpha_name(tag: str) -> str:
    """Name of the value-function decision variable of feeder *tag*."""
    return f"alpha_{tag}"


def _num(x: float) -> str:
    """Signed fixed-point literal (PAMPL takes no exponent notation)."""
    return f"{x:+.10f}"


def _add_master(
    system: dict[str, Any],
    template: dict[str, Any],
    heads: list[HeadProfile],
    cuts: dict[str, list[Cut]],
    trust: dict[str, list[float]] | None,
    net: UpstreamNet,
    *,
    signed: bool = False,
    cut_form: str = "accumulator",
) -> None:
    """Benders master pieces: head adjustments, alpha variables, cuts.

    *signed* lets ``g`` exceed ``p`` (the head may export, ``P < 0``);
    *cut_form* ``"compact"`` writes each cut as one stage-scope row with
    per-block coefficient profiles instead of the running sum below
    (single-stage cases only).

    The head import is ``P_t = p_t + u_t - g_t``: ``p`` the fixed
    profile, ``u`` the load of the ``<tag>_up`` demand (``sink_price =
    0``, a free extra withdrawal) and ``g`` the output of the ``<tag>_dn``
    generator (``g <= p``, so ``P >= 0``); both at unity power factor,
    the reactive withdrawal stays the profile's.  A trust region caps
    ``u_t, g_t <= Delta_t``.  ``alpha_<tag>`` is one phase-scope column
    (cost 1, raw).  Cut ``k``, ``alpha >= V_k + sum_t s_kt (P_t -
    P_kt)``, is written with a running sum ``acc_k`` (a ``block_state``
    decision variable, ``prev`` = previous block, across stages too)::

        acc_k[t] - prev(acc_k) - s_kt (u_t - g_t) = 0      every block t
        alpha - acc_k[T] >= V_k + sum_t s_kt (p_t - P_kt)  last block T

    gtopt user constraints take no per-block coefficients inside a
    ``sum``, hence one row per block.
    """
    gens = system["generator_array"]
    dems = system["demand_array"]
    dvs = system.setdefault("decision_variable_array", [])
    ucs = system.setdefault("user_constraint_array", [])
    blocks = template["simulation"]["block_array"]
    last = int(blocks[-1]["uid"])
    for h in heads:
        nb = len(h.p)
        dn, up = dn_name(h.tag), up_name(h.tag)
        box = trust.get(h.tag) if trust else None
        dn_max = [max(float(pt), 0.0) + (BIG if signed else 0.0) for pt in h.p]
        up_max: Any = BIG
        if box is not None:
            dn_max = [min(a, float(b)) for a, b in zip(dn_max, box)]
            up_max = stage_rows(template, [float(b) for b in box])
        gens.append(
            {
                "uid": _next_uid(gens),
                "name": dn,
                "bus": net.bus_of(h.tag),
                "pmin": 0.0,
                "pmax": stage_rows(template, dn_max),
                "gcost": 0.0,
            }
        )
        dems.append(
            {
                "uid": _next_uid(dems),
                "name": up,
                "bus": net.bus_of(h.tag),
                "lmax": up_max,
                "sink_price": 0.0,
            }
        )
        alpha = alpha_name(h.tag)
        dvs.append(
            {
                "uid": len(dvs) + 1,
                "name": alpha,
                "scope": "phase",
                "lower_bound": 0.0,
                "cost": 1.0,
            }
        )
        for k, cut in enumerate(cuts.get(h.tag, [])):
            if len(cut.p) != nb or len(cut.slope) != nb:
                raise ValueError(f"cut {k} of '{h.tag}' has the wrong length")
            rhs = cut.value + sum(
                sl * (float(pt) - float(pk))
                for sl, pt, pk in zip(cut.slope, h.p, cut.p)
            )
            expr = f"decision_variable('{alpha}').value"
            if cut_form == "compact":
                row = _compact_row(template, h.tag, k, cut, alpha, rhs)
                row["uid"] = len(ucs) + 1
                ucs.append(row)
                continue
            if any(abs(sl) > 1e-9 for sl in cut.slope):
                acc = f"acc_{h.tag}_{k}"
                dvs.append(
                    {
                        "uid": len(dvs) + 1,
                        "name": acc,
                        "lower_bound": -1e12,
                        "upper_bound": 1e12,
                        "link": True,
                        "block_state": True,
                        "initial_value": 0.0,
                    }
                )
                ref = f"decision_variable('{acc}').value"
                for t, blk in enumerate(blocks):
                    sl = cut.slope[t]
                    terms = f"{ref} - prev({ref})"
                    if abs(sl) > 1e-9:
                        terms += (
                            f" {_num(-sl)} * demand('{up}').load"
                            f" {_num(sl)} * generator('{dn}').generation"
                        )
                    ucs.append(
                        {
                            "uid": len(ucs) + 1,
                            "name": f"cutacc_{h.tag}_{k}_b{blk['uid']}",
                            "constraint_type": "raw",
                            "expression": f"{terms} = 0, for(block = {blk['uid']})",
                        }
                    )
                expr += f" - {ref}"
            ucs.append(
                {
                    "uid": len(ucs) + 1,
                    "name": f"cut_{h.tag}_{k}",
                    "constraint_type": "raw",
                    "expression": f"{expr} >= {rhs:.9f}, for(block = {last})",
                }
            )


def _compact_row(
    template: dict[str, Any], tag: str, k: int, cut: Cut, alpha: str, rhs: float
) -> dict[str, Any]:
    """Cut ``k`` of feeder *tag* as one stage-scope row."""
    if len(template["simulation"]["stage_array"]) != 1:
        raise ValueError("cut_form 'compact' needs a single-stage case")
    neg = "[" + ", ".join(f"{-sl:.10f}" for sl in cut.slope) + "]"
    pos = "[" + ", ".join(f"{sl:.10f}" for sl in cut.slope) + "]"
    expr = (
        f"decision_variable('{alpha}').value"
        f" + sum{{b in stage}} {neg} * demand('{up_name(tag)}').load"
        f" + sum{{b in stage}} {pos} * generator('{dn_name(tag)}').generation"
    )
    return {
        "uid": 0,
        "name": f"cut_{tag}_{k}",
        "constraint_type": "raw",
        "scope": "stage",
        "expression": f"{expr} >= {rhs:.9f}",
    }


def build_lagrangian(
    opt: DecompOptions,
    template: dict[str, Any],
    heads: list[HeadProfile],
    lam: dict[str, list[float]],
    room: dict[str, list[float]],
    *,
    net: UpstreamNet | None = None,
) -> dict[str, Any]:
    """Upstream half of the Lagrangian bound at head prices *lam*.

    The master's head adjustment ``P = p + u - g`` is kept, the cuts are
    dropped and the coupling ``P_up = P_feeder`` is priced at ``lam``:
    ``g`` costs ``lam`` (``gcost``), ``u`` earns it (``fcost = lam`` on a
    demand of ``lmax = room``, so serving it saves ``lam`` per MWh).
    The case objective is then ``U(P) - lam.P + lam.(room + p)`` (block
    weights included); see ``vad_decomp_run.lagrangian_bound``.
    """
    pl = build_upstream(opt, template, heads, cuts={}, net=net)
    system = pl["system"]
    system.pop("decision_variable_array", None)
    for h in heads:
        g = _by_name(system["generator_array"], dn_name(h.tag))
        g["gcost"] = stage_rows(template, [float(v) for v in lam[h.tag]])
        g["pmax"] = stage_rows(
            template,
            [max(float(v), 0.0) + (BIG if opt.signed_head else 0.0) for v in h.p],
        )
        u = _by_name(system["demand_array"], up_name(h.tag))
        u["lmax"] = stage_rows(template, [float(v) for v in room[h.tag]])
        # priced as a curtailable load: the bound counts on the constant
        # ``lam * room``, which a sink does not have
        u.pop("sink_price", None)
        u["fcost"] = stage_rows(template, [float(v) for v in lam[h.tag]])
    return pl


# ── monolithic ──────────────────────────────────────────────────────────

_REF_KEYS = (
    "bus",
    "bus_a",
    "bus_b",
    "generator",
    "battery",
    "demand",
    "line",
    "fuel",
)


def build_monolithic(
    opt: DecompOptions,
    feeders: list[FeederCase],
    net: UpstreamNet | None = None,
) -> dict[str, Any]:
    """Every feeder and the substation in one planning.

    Feeder names get a ``<tag>_`` prefix; the head source is dropped
    and the head link hangs from the MV bus, held at ``head_pu`` like
    the feeder cases' ``head_src``.  A DC (``kirchhoff``) upstream with
    LinDistFlow feeders becomes gtopt's mixed per-zone model
    (``ldf_voltage_max``, ``Bus.network_model``): DC upstream, LinDistFlow
    feeders, the head links as boundary branches.
    """
    if not feeders:
        raise ValueError("no feeders")
    net = net if net is not None else substation_net(opt)
    pl = build_upstream(opt, feeders[0].planning, [], net=net)
    # one network model for everything: the feeders' (LinDistFlow)
    pl["options"]["model_options"] = copy.deepcopy(
        feeders[0].planning["options"]["model_options"]
    )
    system = pl["system"]
    system["name"] = "vad_monolithic"
    mo = pl["options"]["model_options"]
    if net.model_options:  # the upstream's own options (e.g. candidate KVL)
        mo.update(copy.deepcopy(net.model_options))
    mixed = net.model == "kirchhoff" and mo.get("network_model") == "lindistflow"
    if mixed:
        # Mixed per-zone model: the upstream keeps the DC power flow
        # (angles, KVL rows), the feeders LinDistFlow; each head link is a
        # boundary branch whose DC end holds w = head_pu^2, the set point
        # the feeder cases assume, and supplies the head Q freely.
        heads_at = {net.bus_of(fc.tag) for fc in feeders}
        for b in system["bus_array"]:
            b["network_model"] = "dc"
            if b["name"] in heads_at:
                b["reference_voltage"] = opt.head_pu
        mo["ldf_voltage_max"] = max(float(fc.head_kv) for fc in feeders)
        mo.setdefault("ldf_boundary_q", "free")
    for fc in feeders:
        fsys = fc.planning["system"]
        for key, arr in fsys.items():
            if not isinstance(arr, list):
                continue
            dest = system.setdefault(key, [])
            for el in arr:
                if key == "bus_array" and el["name"] == HEAD_SRC:
                    continue
                if key == "generator_array" and el["name"] == SOURCE:
                    continue
                new = copy.deepcopy(el)
                new["uid"] = _next_uid(dest)
                new["name"] = f"{fc.tag}_{el['name']}"
                if mixed and key == "bus_array":
                    new["network_model"] = "lindistflow"
                for rk in _REF_KEYS:
                    v = new.get(rk)
                    if isinstance(v, str):
                        new[rk] = (
                            net.bus_of(fc.tag) if v == HEAD_SRC else f"{fc.tag}_{v}"
                        )
                dest.append(new)
    return pl
