# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a :class:`~opendss2gtopt.network.Network` as a gtopt planning.

Mapping (balanced phase-equivalent, MW / MVAr / kV / ohm):

==================  =====================================================
OpenDSS             gtopt
==================  =====================================================
Circuit / Vsource   slack bus (``reference_voltage`` = ``pu``,
                    ``reference_theta`` = 0) + ``source`` import
                    Generator (``--import-cost``) behind the Thevenin
                    impedance; with ``--export-sink`` also the
                    ``source_export`` sink Demand (reverse flow:
                    ``lmax`` = ``--export-cap``, ``sink_price`` =
                    ``--export-price``)
Line / LineCode     Line (``resistance``/``reactance`` ohm at ``voltage``
                    kV, ``tmax`` = normamps rating in MVA); charging ->
                    Bus ``shunt_q``
Line ``switch=y``   Line (1 mohm tie, no rating)
unrated lines       ``loss_envelope`` = feeder-head rating (source
                    impedance, switches): losses kept, flow uncapped
open tie (lindist-  Line ``switchable`` (``--tie-switches switchable``),
flow)               rated at the feeder-head rating
Transformer         Line ``type=transformer`` (ohm referred to bus_b,
                    ``tap_ratio`` = V_a/V_b off-nominal ratio)
RegControl          ``tap_ratio_min``/``tap_ratio_max`` on the regulator's
                    transformer (continuous optimised taps)
Load                Demand (``lmax`` x LoadShape, ``power_factor``)
Generator           Generator (``pmax``, ``power_factor`` or
                    ``qmin``/``qmax`` for model 3)
PVSystem            Generator ``type=pv`` (Pmpp x irradiance, profile)
Storage             Battery (kWh, kW, efficiencies, reserve, SoC)
Capacitor           Bus ``shunt_q`` (rating at 1 pu; switched banks at
                    their present state)
LoadShape           per-block ``lmax`` / generator profile (``daily``)
==================  =====================================================

Distribution-model fields (``vmin_pu``/``vmax_pu``/``reference_voltage``/
``shunt_q``, ``power_factor``, ``qmin``/``qmax``, taps) are
written only with ``network_model = "lindistflow"``; the default ``dc``
output is a plain DC OPF case.
"""

from __future__ import annotations

import logging
import math
from typing import Any

from .network import Network, NetBranch, finalize_capacitor_ratings

logger = logging.getLogger(__name__)

NETWORK_MODELS = ("dc", "lindistflow")
TIME_MODES = ("snapshot", "daily")

_BIG_MVA = 1.0e4
# Reverse-flow sink at the substation (see build_planning).
EXPORT_DEMAND = "source_export"
# One loss segment is the secant at the full rating: on long rural
# feeders (IEEE 34) it overstates the losses several-fold and the
# inflated flows sink the voltages.  16 segments keep the secant error
# below 1/16 of the rating's loss slope.
LDF_LOSS_SEGMENTS = 16


def _pf(p: float, q: float) -> float | None:
    """Signed power factor (negative = leading); None when unity/undefined."""
    s = math.hypot(p, q)
    if s <= 0.0 or abs(q) < 1e-12 * max(1.0, s):
        return None
    pf = abs(p) / s
    return round(math.copysign(pf, q), 9)


def _profile(net: Network, shape: str, nblocks: int) -> list[float]:
    if nblocks == 1 or not shape or shape not in net.loadshapes:
        return [1.0] * nblocks
    mult = net.loadshapes[shape]
    if not mult:
        return [1.0] * nblocks
    if len(mult) >= nblocks:
        step = len(mult) / nblocks
        return [float(mult[int(i * step)]) for i in range(nblocks)]
    return [float(mult[i % len(mult)]) for i in range(nblocks)]


def _r(v: float, nd: int = 9) -> float:
    return float(round(v, nd))


def build_planning(  # pylint: disable=too-many-arguments
    net: Network,
    *,
    name: str | None = None,
    network_model: str = "dc",
    time_mode: str = "snapshot",
    import_cost: float = 50.0,
    der_cost: float = 0.0,
    demand_fail_cost: float | None = None,
    vmin: float = 0.95,
    vmax: float = 1.05,
    optimize_taps: bool = True,
    source_impedance: bool = True,
    loss_segments: int | None = None,
    ldf_loop_rows: str | None = None,
    export_cap: float | None = None,
    export_price: float | None = None,
    export_sink: bool = False,
) -> dict[str, Any]:
    """Return the gtopt planning dict for *net*.

    The substation is an import Generator (``pmin`` = 0: gtopt clamps a
    negative ``pmin``).  With *export_sink* (off by default: the feeder
    only imports and surplus DER is curtailed) it also gets an export
    sink, the Demand ``source_export`` (``type`` = ``export``) at the
    slack bus.  *export_cap* [MW] caps the
    reverse flow (None = the feeder-head envelope, 0 = no export
    element); *export_price* [$/MWh] is the value of an exported MWh, the
    sink's ``sink_price`` (None = *import_cost*: a symmetric exchange,
    which the series losses keep arbitrage-free; 0 = worthless surplus,
    which the losses then make the LP curtail; < 0 = a reverse-flow
    penalty).  A sink has no failure variable: unused export headroom is
    never unserved energy.

    *ldf_loop_rows* (``"off"`` / ``"auto"``) is written to
    ``model_options`` under lindistflow; unset, a meshed LinDistFlow case
    gets a warning (its loop flow split is undetermined without them).
    """
    if network_model not in NETWORK_MODELS:
        raise ValueError(f"unknown network_model '{network_model}'")
    if time_mode not in TIME_MODES:
        raise ValueError(f"unknown time_mode '{time_mode}'")
    if export_cap is not None and export_cap < 0.0:
        raise ValueError(f"export_cap must be >= 0, got {export_cap}")
    if not export_sink and ((export_cap or 0.0) > 0.0 or export_price is not None):
        raise ValueError("export_cap > 0 / export_price need export_sink=True")
    finalize_capacitor_ratings(net)
    ldf = network_model == "lindistflow"
    nblocks = 24 if time_mode == "daily" else 1
    case = name or net.name

    shunt: dict[str, float] = {}
    for br in net.branches:
        if br.charging_mvar > 0.0:
            for b in (br.bus_a, br.bus_b):
                shunt[b] = shunt.get(b, 0.0) + br.charging_mvar / 2.0

    if ldf:
        # Capacitor banks are bus shunts Q = B·|V|² (rating at 1 p.u.);
        # switched banks enter at their present (solved-case) state.
        for cap in net.capacitors:
            steps = cap.extra["steps"]
            states = cap.extra["states"]
            on = sum(st_q for st_q, st in zip(steps, states) if st)
            if on > 0.0:
                shunt[cap.bus] = shunt.get(cap.bus, 0.0) + on

    src_ideal = f"{net.source_bus}_src"
    use_src_z = source_impedance and (net.source_r > 0.0 or net.source_x > 0.0)
    slack = src_ideal if use_src_z else net.source_bus

    buses: list[dict[str, Any]] = []
    names = [slack] + ([net.source_bus] if use_src_z else [])
    names += [b for b in net.buses if b not in names]
    for uid, bname in enumerate(names, start=1):
        kv = net.buses[bname].kv if bname in net.buses else net.source_kv
        bus: dict[str, Any] = {"uid": uid, "name": bname, "voltage": _r(kv, 6)}
        if bname == slack:
            bus["reference_theta"] = 0.0
            if ldf:
                bus["reference_voltage"] = _r(net.source_pu, 6)
        elif ldf:
            bus["vmin_pu"] = vmin
            bus["vmax_pu"] = vmax
        if ldf and shunt.get(bname, 0.0) > 0.0:
            bus["shunt_q"] = _r(shunt[bname])
        buses.append(bus)

    lines: list[dict[str, Any]] = []
    if use_src_z:
        lines.append(
            {
                "uid": 1,
                "name": "source_impedance",
                "bus_a": src_ideal,
                "bus_b": net.source_bus,
                "voltage": _r(net.source_kv, 6),
                "resistance": _r(net.source_r),
                "reactance": _r(max(net.source_x, 1e-9)),
            }
        )
    for br in net.branches:
        if br.normally_open and not ldf:
            logger.warning(
                "line %s: open tie dropped (switchable needs lindistflow)", br.name
            )
            continue
        lines.append(_line_json(br, len(lines) + 1, ldf, optimize_taps))

    blocks = [{"uid": i + 1, "duration": 1} for i in range(nblocks)]
    demands = []
    for uid, ld in enumerate(net.loads, start=1):
        prof = _profile(net, ld.extra.get("shape", ""), nblocks)
        d: dict[str, Any] = {
            "uid": uid,
            "name": ld.name,
            "bus": ld.bus,
            "lmax": [[_r(ld.p_mw * m) for m in prof]],
        }
        pf = _pf(ld.p_mw, ld.q_mvar)
        if ldf and pf is not None:
            d["power_factor"] = pf
        demands.append(d)

    gens: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "source",
            "bus": slack,
            "pmin": 0.0,
            "pmax": _BIG_MVA,
            "gcost": import_cost,
            "type": "import",
        }
    ]
    if ldf:
        gens[0]["qmin"] = -_BIG_MVA
        gens[0]["qmax"] = _BIG_MVA
    profiles: list[dict[str, Any]] = []
    for g in net.generators:
        uid = len(gens) + 1
        gj: dict[str, Any] = {
            "uid": uid,
            "name": g.name,
            "bus": g.bus,
            "pmin": 0.0,
            "pmax": _r(g.p_mw),
            "gcost": der_cost,
            "capacity": _r(g.extra.get("pmpp", g.p_mw)),
        }
        if g.kind == "pv":
            gj["type"] = "pv"
        if ldf:
            if "qmin" in g.extra or "qmax" in g.extra:
                gj["qmin"] = _r(g.extra.get("qmin", 0.0))
                gj["qmax"] = _r(g.extra.get("qmax", 0.0))
            else:
                pf = _pf(g.p_mw, g.q_mvar)
                if pf is not None:
                    gj["power_factor"] = pf
        gens.append(gj)
        shape = g.extra.get("shape", "")
        if nblocks > 1 and shape:
            profiles.append(
                {
                    "uid": len(profiles) + 1,
                    "name": f"{g.name}_profile",
                    "generator": g.name,
                    "profile": [[_profile(net, shape, nblocks)]],
                }
            )

    batteries = []
    for uid, st in enumerate(net.storages, start=1):
        kwh = st.extra["kwh"]
        batteries.append(
            {
                "uid": uid,
                "name": st.name,
                "bus": st.bus,
                "emin": _r(kwh * st.extra["reserve"]),
                "emax": _r(kwh),
                "eini": _r(kwh * st.extra["stored"]),
                "capacity": _r(kwh),
                "input_efficiency": st.extra["eff_charge"],
                "output_efficiency": st.extra["eff_discharge"],
                "pmax_charge": _r(st.p_mw * st.extra["pct_charge"]),
                "pmax_discharge": _r(st.p_mw * st.extra["pct_discharge"]),
            }
        )

    model_options: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "demand_fail_cost": demand_fail_cost,
        "scale_objective": 1,
    }
    if demand_fail_cost is None:  # gtopt's default (1000) applies
        del model_options["demand_fail_cost"]
    if ldf:
        model_options["network_model"] = "lindistflow"
    if loss_segments is None and ldf:
        loss_segments = LDF_LOSS_SEGMENTS
    if loss_segments is not None:
        model_options["loss_segments"] = int(loss_segments)
    if ldf and any(ln.get("ldf_mutual_lines") for ln in lines):
        model_options["ldf_phase_model"] = "coupled"
    if ldf and ldf_loop_rows is not None:
        model_options["ldf_loop_rows"] = ldf_loop_rows
    elif ldf and _num_loops(lines) > 0:
        logger.warning(
            "the network has %d loop(s): set ldf_loop_rows=auto "
            "(--ldf-loop-rows auto) to fix the flow split around them",
            _num_loops(lines),
        )
    system: dict[str, Any] = {
        "name": case,
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
        "line_array": lines,
    }
    envelope = _feeder_envelope(net, demands, gens, batteries)
    _rate_switchable(lines, envelope)
    _rate_unrated_losses(lines, envelope)
    export_mw = envelope if export_cap is None else export_cap
    if export_sink and export_mw > 0.0:
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": EXPORT_DEMAND,
                "type": "export",
                "bus": slack,
                "lmax": [[_r(export_mw)] * nblocks],
                "sink_price": float(
                    import_cost if export_price is None else export_price
                ),
            }
        )
    if batteries:
        system["battery_array"] = batteries
    if profiles:
        system["generator_profile_array"] = profiles
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": model_options,
        },
        "simulation": {
            "block_array": blocks,
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": nblocks, "active": 1}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


# Headroom on the load + DER estimate of the feeder head flow used when
# no branch at the source bus carries a rating.
FEEDER_ENVELOPE_MARGIN = 1.25


def _feeder_envelope(
    net: Network,
    demands: list[dict[str, Any]],
    gens: list[dict[str, Any]],
    batteries: list[dict[str, Any]],
) -> float:
    """Largest plausible feeder-head flow [MVA] (the loss-PWL envelope).

    The rating of the branches at the source bus (the substation
    transformer or the first section) when they carry one; else
    ``FEEDER_ENVELOPE_MARGIN`` x (peak load / power factor + DER and
    battery discharge capacity).
    """
    head = sum(
        br.rating_mva or 0.0
        for br in net.branches
        if net.source_bus in (br.bus_a, br.bus_b)
    )
    if head > 0.0:
        return head
    load = sum(
        max(d["lmax"][0], default=0.0) / abs(d.get("power_factor") or 1.0)
        for d in demands
        if d.get("type") != "export"
    )
    der = sum(float(g.get("capacity", 0.0)) for g in gens[1:])
    der += sum(float(b.get("pmax_discharge", 0.0)) for b in batteries)
    return FEEDER_ENVELOPE_MARGIN * (load + der)


def _num_loops(lines: list[dict[str, Any]]) -> int:
    """Independent loops ``|L| − |B| + k`` of the in-service lines (open
    ties excluded), by union-find."""
    parent: dict[str, str] = {}

    def find(u: str) -> str:
        while parent.setdefault(u, u) != u:
            parent[u] = parent[parent[u]]
            u = parent[u]
        return u

    loops = 0
    for ln in lines:
        if ln.get("switchable"):
            continue
        a, b = find(str(ln["bus_a"])), find(str(ln["bus_b"]))
        if a == b:
            loops += 1
        else:
            parent[a] = b
    return loops


def _rate_switchable(lines: list[dict[str, Any]], envelope: float) -> None:
    """A switchable tie needs a finite rating (its open state zeroes the
    MVA polygon): unrated ties get the feeder envelope as ``tmax``."""
    if not envelope > 0.0:
        return
    for ln in lines:
        if ln.get("switchable") and "tmax_ab" not in ln:
            ln["tmax_ab"] = ln["tmax_ba"] = _r(envelope, 6)


def _rate_unrated_losses(lines: list[dict[str, Any]], envelope: float) -> None:
    """Give every unrated resistive line a ``loss_envelope``.

    gtopt models a line with resistance but no ``tmax`` / capacity /
    ``loss_envelope`` as lossless (its loss PWL has no finite range), so
    the source impedance, switches and unrated sections get the feeder
    envelope: their losses stay modelled and their flow stays uncapped.
    """
    if not envelope > 0.0:
        return
    for ln in lines:
        rated = any(k in ln for k in ("tmax_ab", "tmax_ba", "capacity"))
        if float(ln.get("resistance", 0.0)) > 0.0 and not rated:
            ln.setdefault("loss_envelope", _r(envelope, 6))


def _line_json(
    br: NetBranch, uid: int, ldf: bool, optimize_taps: bool
) -> dict[str, Any]:
    line: dict[str, Any] = {
        "uid": uid,
        "name": br.name,
        "bus_a": br.bus_a,
        "bus_b": br.bus_b,
        "voltage": _r(br.kv, 6),
        "resistance": _r(br.r),
        "reactance": _r(br.x),
    }
    if br.kind == "transformer":
        line["type"] = "transformer"
        if abs(br.tap - 1.0) > 1e-12:
            line["tap_ratio"] = _r(br.tap)
    elif br.kind == "switch":
        line["type"] = "switch"
    if ldf and br.normally_open:
        line["switchable"] = True
    if ldf and br.phase and br.mutuals:
        # three-phase LinDistFlow: the line's row of Z_abc
        line["ldf_phase"] = br.phase
        line["ldf_mutual_lines"] = [m[0] for m in br.mutuals]
        line["ldf_mutual_resistance"] = [_r(m[1]) for m in br.mutuals]
        line["ldf_mutual_reactance"] = [_r(m[2]) for m in br.mutuals]
    if br.rating_mva:
        line["tmax_ab"] = _r(br.rating_mva, 6)
        line["tmax_ba"] = _r(br.rating_mva, 6)
    reg = br.regulator
    if ldf and optimize_taps and reg is not None:
        # OpenDSS taps the regulated winding (usually 2): V_b/V_a = t, so
        # gtopt's V_a/V_b ratio spans [1/maxtap, 1/mintap].
        line["tap_ratio_min"] = _r(1.0 / reg["maxtap"])
        line["tap_ratio_max"] = _r(1.0 / reg["mintap"])
    return line
