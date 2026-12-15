# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt JSON of a reconstructed network (transmission backbone + feeders).

Three network variants (``CaseOptions.variant``):

``"mixed"``  (default)
    gtopt's mixed per-zone model under ``network_model = lindistflow``:
    the backbone buses (substations, plant connections, the 23 / 33 kV
    lines) are ``Bus.network_model = "dc"`` (angles, Kirchhoff), the
    feeders LinDistFlow.  Each substation that heads feeders gets an MV
    bus ``<sub>_mv``; the branch ``hd_<sub>`` between the two is the
    boundary branch (w = 1 p.u. at the DC end, optional on-load taps).
``"ldf"``
    every bus LinDistFlow (one radial-or-meshed LinDistFlow network,
    the slack bus holds ``source_v_pu``).
``"dc_equiv"``
    the classic transmission view: DC backbone only, each substation's
    feeders replaced by one equivalent load (the sum of their demands).

One bus per kept tree node (feeder head, transformers, junctions), one
line per segment with its series impedance in ohm, one demand per
transformer with its per-block MW.  All impedances are referred to the
case voltage ``kv`` (the per-unit value of a 33 kV line is kept).
Without plants, one ``import`` unit per source is added (pilot cases).
"""

from __future__ import annotations

import math
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from gridrecon2gtopt.electrical import Conductor, Segment
from gridrecon2gtopt.topology import FeederTree

VARIANTS = ("mixed", "ldf", "dc_equiv")


@dataclass(frozen=True)
class CaseOptions:  # pylint: disable=too-many-instance-attributes
    """Case-level options."""

    name: str = "coyhaique"
    kv: float = 23.0
    vmin_pu: float = 0.925  # NTSyCS distribution band +-7.5 %
    vmax_pu: float = 1.075
    #: voltage band of the backbone buses (used by the "ldf" variant)
    backbone_vmin_pu: float = 0.90
    backbone_vmax_pu: float = 1.10
    source_v_pu: float = 1.03  # slack bus setpoint ("ldf" variant)
    power_factor: float = 0.95
    import_cost: float = 100.0
    demand_fail_cost: float = 1000.0
    #: objective scale (gtopt default for real-system cost magnitudes)
    scale_objective: float = 1000.0
    loss_segments: int = 8
    network_model: str = "lindistflow"
    ac_check: str = "report"
    #: mixed variant: the whole-system ``ac_check`` too
    #: (``ac_check_lindistflow = "system"``)
    system_ac_check: bool = False
    variant: str = "ldf"
    #: on-load tap range of the boundary branches ``hd_<sub>`` [p.u.]
    head_tap: tuple[float, float] | None = None
    #: series impedance of a boundary branch without a published
    #: transformer [ohm]
    head_r_ohm: float = 0.01
    head_x_ohm: float = 0.05
    head_mva: float = 30.0
    blocks: Mapping[str, float] = field(
        default_factory=lambda: {"peak": 1.0, "valley": 0.4, "midday": 0.7}
    )
    #: block durations [h] (default 1 h each)
    durations: Mapping[str, float] | None = None
    #: stage uid of each block, in block order (consecutive runs, e.g.
    #: one stage per month); None: one stage holds every block
    stages: Sequence[int] | None = None
    #: write the WGS84 ``lat`` / ``lon`` of the buses (map metadata for
    #: the GUI map view; not read by the LP)
    geo: bool = True


def stage_split(
    values: Sequence[float], stages: Sequence[int] | None
) -> list[list[float]]:
    """Per-block ``values`` as the ``[stage][block]`` rows of a gtopt
    schedule (each stage's blocks in order); one row without ``stages``."""
    if stages is None:
        return [list(values)]
    if len(stages) != len(values):
        raise ValueError(f"{len(values)} block values for {len(stages)} blocks")
    rows: list[list[float]] = []
    last = None
    for st, v in zip(stages, values):
        if st != last:
            rows.append([])
            last = st
        rows[-1].append(v)
    return rows


def stage_array(stages: Sequence[int] | None, nblocks: int) -> list[dict[str, Any]]:
    """gtopt ``stage_array``: one stage per run of equal ``stages``."""
    if stages is None:
        return [{"uid": 1, "first_block": 0, "count_block": nblocks, "active": 1}]
    out: list[dict[str, Any]] = []
    for i, st in enumerate(stages):
        if out and out[-1]["uid"] == st:
            out[-1]["count_block"] += 1
            continue
        if any(o["uid"] == st for o in out):
            raise ValueError(f"stage {st}: its blocks must be consecutive")
        out.append({"uid": int(st), "first_block": i, "count_block": 1, "active": 1})
    return out


@dataclass(frozen=True)
class BackboneLine:  # pylint: disable=too-many-instance-attributes
    """A line (or transformer) between backbone buses with its series
    impedance in ohm at the case voltage."""

    a: str
    b: str
    r_ohm: float
    x_ohm: float
    mva: float
    name: str = ""
    tap_min: float | None = None
    tap_max: float | None = None
    transformer: bool = False

    @classmethod
    def from_conductor(
        cls, a: str, b: str, km: float, c: Conductor, kv: float
    ) -> BackboneLine:
        """Catalogue conductor over ``km``."""
        km = max(km, 1e-3)
        return cls(
            a,
            b,
            c.r_ohm_km * km,
            c.x_ohm_km * km,
            math.sqrt(3.0) * kv * c.amps / 1000.0,
        )


@dataclass(frozen=True)
class Regulator:
    """A step voltage regulator at the parent end of the segment that
    feeds ``child`` (a tree node of ``feeder``)."""

    feeder: str
    child: str
    tap_min: float = 0.9
    tap_max: float = 1.1


def _line(
    name: str, a: str, b: str, km: float, c: Conductor, kv: float, *, uid: int
) -> dict[str, Any]:
    """A gtopt line: series impedance in ohm, rating = ampacity MVA."""
    mva = math.sqrt(3.0) * kv * c.amps / 1000.0
    km = max(km, 1e-3)
    return {
        "uid": uid,
        "name": name,
        "bus_a": a,
        "bus_b": b,
        "voltage": kv,
        "resistance": round(c.r_ohm_km * km, 6),
        "reactance": round(c.x_ohm_km * km, 6),
        "tmax_ab": round(mva, 4),
        "tmax_ba": round(mva, 4),
    }


def _branch(
    name: str, bl: BackboneLine, kv: float, *, uid: int, a: str = "", b: str = ""
) -> dict[str, Any]:
    out: dict[str, Any] = {
        "uid": uid,
        "name": name,
        "bus_a": a or bl.a,
        "bus_b": b or bl.b,
        "voltage": kv,
        "resistance": round(bl.r_ohm, 6),
        "reactance": round(bl.x_ohm, 6),
        "tmax_ab": round(bl.mva, 4),
        "tmax_ba": round(bl.mva, 4),
    }
    if bl.transformer or bl.tap_min is not None:
        out["type"] = "transformer"
    if bl.tap_min is not None and bl.tap_max is not None:
        out["tap_ratio_min"] = bl.tap_min
        out["tap_ratio_max"] = bl.tap_max
    return out


def _geo(
    opts: CaseOptions,
    xy: tuple[float, float] | None,
    to_lonlat: Callable[[float, float], tuple[Any, Any]] | None,
) -> dict[str, Any]:
    """WGS84 ``lat`` / ``lon`` of a projected tree node (empty when
    geo output is off or the projection is unknown)."""
    if not opts.geo or to_lonlat is None or xy is None:
        return {}
    lon, lat = to_lonlat(*xy)
    return {"lat": round(float(lat), 7), "lon": round(float(lon), 7)}


def _node_names(tree: FeederTree, head_bus: str) -> dict[str, str]:
    """Bus names: the head bus for the head, ``tx<id>`` for transformers,
    ``j<feeder>_<k>`` (k in BFS order, deterministic) for junctions."""
    names: dict[str, str] = {}
    k = 0
    for n in tree.xy:
        if n == tree.head:
            names[n] = head_bus
        elif n in tree.kva:
            names[n] = f"tx{n}"
        else:
            k += 1
            names[n] = f"j{tree.feeder}_{k}"
    return names


class _Builder:  # pylint: disable=too-many-instance-attributes
    """Accumulates the arrays of the planning."""

    def __init__(self, opts: CaseOptions) -> None:
        self.opts = opts
        self.buses: dict[str, dict[str, Any]] = {}
        self.lines: list[dict[str, Any]] = []
        self.demands: list[dict[str, Any]] = []
        self.factors = list(opts.blocks.values())

    def bus(self, name: str, zone: str = "", **extra: Any) -> None:
        if name in self.buses:
            self.buses[name].update(extra)
            return
        o = self.opts
        backbone = zone == "dc"
        self.buses[name] = {
            "uid": len(self.buses) + 1,
            "name": name,
            "voltage": o.kv,
            "vmin_pu": o.backbone_vmin_pu if backbone else o.vmin_pu,
            "vmax_pu": o.backbone_vmax_pu if backbone else o.vmax_pu,
            **({"network_model": "dc"} if backbone and o.variant == "mixed" else {}),
            **extra,
        }

    def demand(self, name: str, bus: str, peak: float) -> None:
        self.demands.append(
            {
                "uid": len(self.demands) + 1,
                "name": name,
                "bus": bus,
                "lmax": stage_split(
                    [round(peak * f, 6) for f in self.factors], self.opts.stages
                ),
                "power_factor": self.opts.power_factor,
            }
        )


def build_case(  # pylint: disable=too-many-arguments,too-many-locals,too-many-branches
    trees: Sequence[FeederTree],
    segments: Mapping[str, Sequence[Segment]],
    peak_mw: Mapping[str, float],
    head_bus: Mapping[str, str],
    opts: CaseOptions,
    *,
    generators: Sequence[Mapping[str, Any]] = (),
    backbone: Sequence[BackboneLine] = (),
    slack: str | None = None,
    regulators: Sequence[Regulator] = (),
    head_tx: Mapping[str, BackboneLine] | None = None,
    positions: Mapping[str, tuple[float, float]] | None = None,
    to_lonlat: Callable[[float, float], tuple[Any, Any]] | None = None,
) -> dict[str, Any]:
    """The gtopt planning dict.

    ``head_bus`` maps each feeder (tree) to its substation bus name;
    ``peak_mw`` is the peak per transformer id; block MW = peak x block
    factor.  ``backbone`` adds lines between substations.  With ``slack``
    only that bus is the reference; without it every substation is its
    own island.  ``head_tx`` gives the boundary branch of a substation
    (its HV/MV transformer) when published; otherwise ``opts.head_*``.
    With ``opts.geo``, ``positions`` (bus name -> (lon, lat)) and
    ``to_lonlat`` (the inverse projection of the tree coordinates) give
    the buses their WGS84 ``lat`` / ``lon``.
    """
    if opts.variant not in VARIANTS:
        raise ValueError(f"variant {opts.variant!r} not in {VARIANTS}")
    b = _Builder(opts)
    mixed = opts.variant == "mixed"
    sources = [slack] if slack else sorted(set(head_bus.values()))
    for src in sources:  # one reference per island
        ref: dict[str, Any] = {"reference_theta": 0.0}
        if opts.variant != "mixed":
            ref["reference_voltage"] = opts.source_v_pu
        b.bus(src, "dc", **ref)
    for i, bl in enumerate(backbone):
        b.bus(bl.a, "dc")
        b.bus(bl.b, "dc")
        name = bl.name or f"bb_{bl.a}_{bl.b}"
        if any(ln["name"] == name for ln in b.lines):
            name = f"{name}_{i + 1}"
        b.lines.append(_branch(name, bl, opts.kv, uid=len(b.lines) + 1))
    if opts.variant == "dc_equiv":
        agg: dict[str, float] = {}
        for tree in trees:
            sub = head_bus[tree.feeder]
            b.bus(sub, "dc")
            agg[sub] = agg.get(sub, 0.0) + sum(peak_mw.get(n, 0.0) for n in tree.kva)
        for sub, p in sorted(agg.items()):
            if p > 0.0:
                b.demand(f"eq_{sub}", sub, p)
    else:
        regs = {(r.feeder, r.child): r for r in regulators}
        heads_done: set[str] = set()
        for tree in trees:
            sub = head_bus[tree.feeder]
            b.bus(sub, "dc")
            mv = f"{sub}_mv"
            if sub not in heads_done:
                heads_done.add(sub)
                if mixed:
                    # the LinDistFlow AC check of the mixed model needs a
                    # reference in each LinDistFlow area: the DC end of its
                    # boundary branch, at the LP's boundary w = 1 p.u.
                    b.bus(sub, "dc", reference_voltage=1.0)
                b.bus(mv)
                hb = (head_tx or {}).get(sub) or BackboneLine(
                    sub,
                    mv,
                    opts.head_r_ohm,
                    opts.head_x_ohm,
                    opts.head_mva,
                    tap_min=opts.head_tap[0] if opts.head_tap else None,
                    tap_max=opts.head_tap[1] if opts.head_tap else None,
                    transformer=True,
                )
                b.lines.append(
                    _branch(f"hd_{sub}", hb, opts.kv, uid=len(b.lines) + 1, a=sub, b=mv)
                )
            names = _node_names(tree, mv)
            for n, xy in tree.xy.items():
                b.bus(names[n], **_geo(opts, xy, to_lonlat))
            for seg in segments[tree.feeder]:
                parent = names[seg.parent]
                reg = regs.get((tree.feeder, seg.child))
                if reg is not None:
                    rb = f"reg{tree.feeder}"
                    b.bus(rb, **_geo(opts, tree.xy.get(seg.parent), to_lonlat))
                    b.lines.append(
                        _branch(
                            f"reg_{tree.feeder}",
                            BackboneLine(
                                parent,
                                rb,
                                0.01,
                                0.05,
                                30.0,
                                tap_min=reg.tap_min,
                                tap_max=reg.tap_max,
                            ),
                            opts.kv,
                            uid=len(b.lines) + 1,
                        )
                    )
                    parent = rb
                uid = len(b.lines) + 1
                b.lines.append(
                    _line(
                        f"f{tree.feeder}_{uid}",
                        parent,
                        names[seg.child],
                        seg.km,
                        seg.conductor,
                        opts.kv,
                        uid=uid,
                    )
                )
            for n in tree.kva:
                p = peak_mw.get(n, 0.0)
                if p > 0.0:
                    b.demand(f"d{n}", names[n], p)
    gens: list[dict[str, Any]] = []
    if not generators:
        for src in sources:
            gens.append(
                {
                    "uid": len(gens) + 1,
                    "name": f"import_{src}",
                    "bus": src,
                    "pmin": -1000.0,
                    "pmax": 1000.0,
                    "gcost": opts.import_cost,
                    "type": "import",
                    "qmin": -1000.0,
                    "qmax": 1000.0,
                }
            )
    if opts.geo:
        for name, (lon, lat) in (positions or {}).items():
            if name in b.buses:
                b.bus(name, lat=round(float(lat), 7), lon=round(float(lon), 7))
    for g in generators:
        if g["bus"] not in b.buses:
            raise ValueError(f"generator {g['name']}: unknown bus {g['bus']}")
        gens.append({"uid": len(gens) + 1, **g})
    return _planning(opts, b, gens, mixed)


def _planning(
    opts: CaseOptions, b: _Builder, gens: list[dict[str, Any]], mixed: bool
) -> dict[str, Any]:
    dur = opts.durations or {}
    model: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "demand_fail_cost": opts.demand_fail_cost,
        "scale_objective": opts.scale_objective,
        "loss_segments": opts.loss_segments,
        "use_line_losses": True,
    }
    if opts.variant != "dc_equiv":
        model["network_model"] = opts.network_model
        model["ldf_ac_check"] = opts.ac_check
        if opts.ac_check == "slp":
            model["ldf_slp_iterations"] = 12
            model["ldf_q_loss_segments"] = 8
        if mixed:
            # the per-bus ``network_model`` acts only with a threshold set:
            # every bus is at the case voltage, so the threshold keeps the
            # unmarked (feeder) buses in the LinDistFlow zone
            model["ldf_voltage_max"] = opts.kv
            model["ldf_boundary_q"] = "pf_band"
            if opts.system_ac_check:
                # one AC power flow of backbone + feeders;
                # an undispatched unit holds no voltage
                model["ac_check"] = "report"
                model["ac_check_lindistflow"] = "system"
                model["ac_check_pv_dispatched"] = True
    elif opts.ac_check != "off":
        # DC network: AC validation of the DC dispatch on every block
        model["ac_check"] = "report"
        model["ac_check_blocks"] = "all"
        if opts.system_ac_check:
            # the same unit voltage control as the mixed check: an
            # undispatched unit holds no voltage, and a PV unit that cannot
            # hold its bus (end of a resistive line) is released at its Q
            # limit 
            model["ac_check_pv_dispatched"] = True
            model["ac_check_q_limits_retry"] = True
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": model,
        },
        "simulation": {
            "block_array": [
                {"uid": i + 1, "name": n, "duration": float(dur.get(n, 1.0))}
                for i, n in enumerate(opts.blocks)
            ],
            "stage_array": stage_array(opts.stages, len(opts.blocks)),
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": opts.name,
            "bus_array": list(b.buses.values()),
            "generator_array": gens,
            "demand_array": b.demands,
            "line_array": b.lines,
        },
    }
