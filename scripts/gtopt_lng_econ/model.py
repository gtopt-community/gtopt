"""Case description of the LNG economics cases and its gtopt JSON.

One :class:`Case` holds a tiny single-bus power system (generators, one
demand), LNG terminals (tank, cargoes, surplus outlet, boil-off, spot
cargoes, send-out limit, terminal value), an optional gas network (nodes,
radial pipes, city demands, pipeline supplies, gas turbines) and an
optional CO₂ price.  Per-block data are flat lists over all the blocks of
the horizon (stage after stage); per-stage data are lists over stages.

The same description feeds :func:`gtopt_lng_econ.lp_ref.solve` (the scipy
reference) and :func:`to_planning` (the gtopt input), so the two see the
same data by construction.  A ``Reservoir`` twin of a terminal
(:attr:`Terminal.as_reservoir`) writes the tank as a hydro reservoir
(tank = reservoir, cargo = inflow, flare = spill) for the consistency
check of the analogy.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

#: Sentinel of an unlimited capacity in the JSON (gtopt reads no bound).
BIG = 1.0e9


@dataclass
class Gen:
    """A generator on the single bus ``b1``.

    ``cap`` is a scalar or a per-block list [MW]; ``gcost`` the variable
    (non-fuel for tank-fed units) cost [USD/MWh]; ``co2_rate`` the
    emission rate [tCO₂/MWh] priced by :attr:`Case.co2_price`.
    """

    name: str
    cap: float | list[float]
    gcost: float
    co2_rate: float = 0.0
    bus: str = "b1"


@dataclass
class Link:
    """A generator drawing tank gas at ``hr`` [m³ LNG/MWh]."""

    gen: str
    hr: float


@dataclass
class Terminal:  # pylint: disable=too-many-instance-attributes
    """An LNG terminal (see ``include/gtopt/lng_terminal.hpp``)."""

    name: str
    emax: float
    eini: float
    delivery: list[float]
    links: list[Link] = field(default_factory=list)
    emin: float = 0.0
    delivery_cost: float = 0.0
    delivery_mode: str = "arrival"
    surplus_mode: str = "hard"
    diversion_cost: float | None = None
    diversion_value: float = 0.0
    #: Flare O&M [USD/m³ LNG]; None = gtopt's default (1.1).
    flare_om: float | None = None
    #: Flare rate cap [m³ LNG/h] (default 1000, written explicitly: the
    #: cells are sized for it, gtopt's own default is the 20 m³/h BOG
    #: scale).
    flare_rate_max: float | None = None
    annual_standing_loss: float = 0.0
    #: Boil-off handling cost [USD/m³ LNG lost]; None = gtopt's default,
    #: the flare O&M (1.1).
    boil_off_cost: float | None = None
    sendout_max: float | None = None
    gas_node: str | None = None
    regas_factor: float = 0.6
    spot_volume: float = 0.0
    spot_max: list[float] | None = None
    spot_cost: float = 0.0
    efin: float | None = None
    efin_cost: float | None = None
    ecost: float = 0.0
    room_bound: bool = True
    as_reservoir: bool = False
    #: Probe inflow [m³] per stage, at its first block (the λ finite
    #: difference of :mod:`gtopt_lng_econ.marginal`; never written).
    probe_inflow: dict[int, float] = field(default_factory=dict)

    def flare_cost(self) -> float:
        """Flare O&M [USD/m³ LNG] of the flare outlet (default 1.1)."""
        return 1.1 if self.flare_om is None else self.flare_om

    def flare_capacity(self) -> float:
        """Flare rate cap [m³ LNG/h] (default 1000)."""
        return 1000.0 if self.flare_rate_max is None else self.flare_rate_max

    def bog_cost(self) -> float:
        """Boil-off handling cost [USD/m³ LNG lost] (default: flare O&M)."""
        return self.flare_cost() if self.boil_off_cost is None else self.boil_off_cost

    def flare_node(self) -> str:
        """Gas node of the flare: ``gas_node``, else ``<name>_gas``."""
        return self.gas_node if self.gas_node is not None else f"{self.name}_gas"

    def reroute_cost(self) -> float:
        """Net release cost [USD/m³]: diversion_cost (3.21) − value."""
        dc = 3.21 if self.diversion_cost is None else self.diversion_cost
        return dc - self.diversion_value

    def outlet_cost(self) -> float | None:
        """Cost of the surplus outlet [USD/m³]; None in hard mode."""
        if self.surplus_mode == "flare":
            return self.flare_cost()
        if self.surplus_mode == "reroute":
            return self.reroute_cost()
        return None


@dataclass
class GasNode:
    """A gas-network node (pressure band wide enough never to bind)."""

    name: str


@dataclass
class GasPipe:
    """A radial pipe ``a → b`` with flow cap ``fmax`` [km³/h]."""

    name: str
    a: str
    b: str
    fmax: float
    weymouth_k: float = 0.01


@dataclass
class GasDemand:
    """A city gas load [km³/h] with a shedding cost [USD/km³]."""

    name: str
    node: str
    load: float
    fail_cost: float


@dataclass
class GasSupply:
    """A pipeline / field supply [km³/h] at ``cost`` [USD/km³]."""

    name: str
    node: str
    fmax: float
    cost: float


@dataclass
class GasTurbine:
    """A generator fed from a gas node at ``hr`` [km³/MWh]."""

    gen: str
    node: str
    hr: float


@dataclass
class Line:
    """A transmission line ``a → b`` (DC flow; losses only in gtopt).

    ``r`` / ``x`` [Ω] at ``kv`` [kV]; ``tmax`` [MW] both directions.
    """

    name: str
    a: str
    b: str
    tmax: float
    r: float = 0.0
    x: float = 10.0
    kv: float = 220.0


@dataclass
class Case:  # pylint: disable=too-many-instance-attributes
    """A tiny planning case (single bus ``b1``)."""

    name: str
    stages: list[list[float]]
    demand: float | list[float]
    gens: list[Gen]
    terminals: list[Terminal] = field(default_factory=list)
    gas_nodes: list[GasNode] = field(default_factory=list)
    gas_pipes: list[GasPipe] = field(default_factory=list)
    gas_demands: list[GasDemand] = field(default_factory=list)
    gas_supplies: list[GasSupply] = field(default_factory=list)
    gas_turbines: list[GasTurbine] = field(default_factory=list)
    voll: float = 1000.0
    co2_price: float = 0.0
    buses: list[str] = field(default_factory=lambda: ["b1"])
    lines: list[Line] = field(default_factory=list)
    #: Loads of the other buses [MW] (``demand`` is the load of ``b1``).
    bus_demands: dict[str, float | list[float]] = field(default_factory=dict)
    #: gtopt line-loss options (``line_losses_mode`` etc.); the scipy
    #: reference is lossless.
    loss_options: dict[str, Any] = field(default_factory=dict)

    def demand_of(self, bus: str) -> list[float]:
        """Per-block load of ``bus`` [MW]."""
        if bus == "b1":
            return self.per_block(self.demand)
        return self.per_block(self.bus_demands.get(bus, 0.0))

    @property
    def durations(self) -> list[float]:
        """Block durations [h], flat over the horizon."""
        return [d for st in self.stages for d in st]

    @property
    def stage_of_block(self) -> list[int]:
        """Stage index of every block."""
        return [s for s, st in enumerate(self.stages) for _ in st]

    def first_blocks(self) -> list[int]:
        """Flat index of the first block of every stage."""
        out, k = [], 0
        for st in self.stages:
            out.append(k)
            k += len(st)
        return out

    def per_block(self, value: float | list[float]) -> list[float]:
        """Broadcast a scalar to every block (a list is returned as is)."""
        if isinstance(value, list):
            if len(value) != len(self.durations):
                raise ValueError(f"{self.name}: per-block list of wrong length")
            return list(value)
        return [float(value)] * len(self.durations)

    def gen(self, name: str) -> Gen:
        """The generator called ``name``."""
        for g in self.gens:
            if g.name == name:
                return g
        raise KeyError(name)


# ── gtopt JSON ──────────────────────────────────────────────────────────


def _by_stage(case: Case, flat: list[float]) -> list[list[float]]:
    out, k = [], 0
    for st in case.stages:
        out.append(flat[k : k + len(st)])
        k += len(st)
    return out


def _simulation(case: Case, method: str, scenarios: int) -> dict[str, Any]:
    blocks, stages, phases = [], [], []
    k = 0
    for s, st in enumerate(case.stages):
        stages.append(
            {"uid": s + 1, "first_block": k, "count_block": len(st), "active": 1}
        )
        for d in st:
            k += 1
            blocks.append({"uid": k, "duration": d})
        phases.append({"uid": s + 1, "first_stage": s, "count_stage": 1})
    sim: dict[str, Any] = {
        "block_array": blocks,
        "stage_array": stages,
        "scenario_array": [
            {"uid": i + 1, "probability_factor": 1.0 / scenarios}
            for i in range(scenarios)
        ],
    }
    if method == "sddp":
        sim["phase_array"] = phases
        sim["scene_array"] = [
            {
                "uid": i + 1,
                "name": f"scene{i + 1}",
                "first_scenario": i,
                "count_scenario": 1,
            }
            for i in range(scenarios)
        ]
    return sim


def _terminal_json(case: Case, t: Terminal, uid: int) -> dict[str, Any]:
    js: dict[str, Any] = {
        "uid": uid,
        "name": t.name,
        "emin": t.emin,
        "emax": t.emax,
        "eini": t.eini,
        "annual_standing_loss": t.annual_standing_loss,
        "delivery": t.delivery,
        "delivery_mode": t.delivery_mode,
        "surplus_mode": t.surplus_mode,
        "use_state_variable": True,
        "generators": [{"generator": lk.gen, "heat_rate": lk.hr} for lk in t.links],
    }
    if t.delivery_cost:
        js["delivery_cost"] = t.delivery_cost
    if not t.room_bound:
        js["room_bound"] = False
    if t.surplus_mode == "reroute":
        # gtopt needs the net-back (diversion_value ≥ diversion_cost).
        if t.diversion_cost is not None:
            js["diversion_cost"] = t.diversion_cost
        js["diversion_value"] = t.diversion_value
    if t.sendout_max is not None:
        js["sendout_max"] = t.sendout_max
    if t.gas_node is not None or t.surplus_mode == "flare":
        js["gas_node"] = t.flare_node()
        js["regas_factor"] = t.regas_factor
    if t.surplus_mode == "flare":
        # Gas-side flare at the gas node, in km³ of gas (ρ km³/m³ LNG).
        if t.flare_om is not None:
            js["flare_cost"] = t.flare_om / t.regas_factor
        js["flare_capacity"] = t.flare_capacity() * t.regas_factor
    if t.spot_volume > 0 and t.spot_max is not None:
        js["spot_cargo_volume"] = t.spot_volume
        js["spot_cargo_max"] = t.spot_max
        js["spot_cost"] = t.spot_cost
    if t.efin is not None:
        js["efin"] = t.efin
        # A 0 cost keeps `efin` hard: a bare `efin_cost: 0` is an input
        # error in gtopt (#1104).
        if t.efin_cost is not None and t.efin_cost > 0.0:
            js["efin_cost"] = t.efin_cost
    if t.ecost:
        js["ecost"] = t.ecost
    if t.boil_off_cost is not None:
        js["boil_off_handling_cost"] = t.boil_off_cost
    elif t.flare_om is not None and t.annual_standing_loss:
        # gtopt's default follows its flare_cost; the model's 1.1.
        js["boil_off_handling_cost"] = t.bog_cost()
    del case  # the stage count is implied by `delivery`
    return js


def _reservoir_twin(case: Case, t: Terminal, uid: int, system: dict[str, Any]) -> None:
    """Write terminal ``t`` as a hydro reservoir (tank twin).

    Tank = reservoir (fcr 1: volume in m³, flows in m³/h), the cargo = a
    uniform inflow, the flare = the reservoir spillway at the flare O&M,
    the linked plant = a turbine of production factor 1 / heat rate.
    """
    if len(t.links) != 1 or t.delivery_mode != "uniform" or t.surplus_mode != "flare":
        raise ValueError("reservoir twin needs one link, uniform, flare")
    link = t.links[0]
    jin, jout = f"j_{t.name}", f"j_{t.name}_sea"
    system.setdefault("junction_array", []).extend(
        [
            {"uid": 2 * uid - 1, "name": jin},
            {"uid": 2 * uid, "name": jout, "drain": True},
        ]
    )
    system.setdefault("waterway_array", []).append(
        {
            "uid": uid,
            "name": f"ww_{t.name}",
            "junction_a": jin,
            "junction_b": jout,
            "fmin": 0.0,
            "fmax": BIG,
        }
    )
    rates = []
    for s, st in enumerate(case.stages):
        span = sum(st)
        rates.append([t.delivery[s] / span for _ in st])
    system.setdefault("flow_array", []).append(
        {
            "uid": uid,
            "name": f"inflow_{t.name}",
            "direction": 1,
            "junction": jin,
            "discharge": [rates],
        }
    )
    system.setdefault("reservoir_array", []).append(
        {
            "uid": uid,
            "name": t.name,
            "junction": jin,
            "capacity": t.emax,
            "emin": t.emin,
            "emax": t.emax,
            "eini": t.eini,
            "flow_conversion_rate": 1.0,
            "annual_standing_loss": t.annual_standing_loss,
            "spill_om_cost": 0.0,
            "spillway_capacity": t.flare_capacity(),
            "spillway_cost": t.flare_cost(),
            "use_state_variable": True,
        }
    )
    system.setdefault("turbine_array", []).append(
        {
            "uid": uid,
            "name": f"tur_{t.name}",
            "waterway": f"ww_{t.name}",
            "generator": link.gen,
            "production_factor": 1.0 / link.hr,
        }
    )


def _gas_json(case: Case, system: dict[str, Any]) -> None:
    nodes = [n.name for n in case.gas_nodes]
    # The flare of a terminal without a gas network sits on its own node.
    nodes += [
        t.flare_node()
        for t in case.terminals
        if t.surplus_mode == "flare"
        and not t.as_reservoir
        and t.flare_node() not in nodes
    ]
    if not nodes:
        return
    system["gas_node_array"] = [
        {"uid": i + 1, "name": n, "pmin": 30, "pmax": 70} for i, n in enumerate(nodes)
    ]
    if not case.gas_nodes:
        return
    system["gas_pipe_array"] = [
        {
            "uid": i + 1,
            "name": p.name,
            "gas_node_a": p.a,
            "gas_node_b": p.b,
            "weymouth_k": p.weymouth_k,
            "fmax": p.fmax,
            "segments": 4,
        }
        for i, p in enumerate(case.gas_pipes)
    ]
    if case.gas_demands:
        system["gas_demand_array"] = [
            {
                "uid": i + 1,
                "name": d.name,
                "gas_node": d.node,
                "load": d.load,
                "fail_cost": d.fail_cost,
            }
            for i, d in enumerate(case.gas_demands)
        ]
    if case.gas_supplies:
        system["gas_supply_array"] = [
            {
                "uid": i + 1,
                "name": s.name,
                "gas_node": s.node,
                "fmax": s.fmax,
                "cost": s.cost,
            }
            for i, s in enumerate(case.gas_supplies)
        ]
    if case.gas_turbines:
        system["gas_turbine_array"] = [
            {
                "uid": i + 1,
                "name": f"{g.gen}_gas",
                "generator": g.gen,
                "gas_node": g.node,
                "heat_rate": g.hr,
            }
            for i, g in enumerate(case.gas_turbines)
        ]


def _co2_json(case: Case, system: dict[str, Any]) -> None:
    emitters = [g for g in case.gens if g.co2_rate > 0]
    if case.co2_price <= 0 or not emitters:
        return
    system["emission_array"] = [{"uid": 1, "name": "co2"}]
    system["emission_zone_array"] = [
        {"uid": 1, "name": "co2_tax", "emission": "co2", "price": case.co2_price}
    ]
    system["emission_source_array"] = [
        {
            "uid": i + 1,
            "name": f"{g.name}_co2",
            "generator": g.name,
            "zone": "co2_tax",
            "emission": "co2",
            "rate": g.co2_rate,
        }
        for i, g in enumerate(emitters)
    ]


def to_planning(
    case: Case,
    method: str = "monolithic",
    scenario_caps: dict[str, list[list[float]]] | None = None,
    sddp_options: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """The gtopt planning JSON of ``case``.

    ``method`` is ``"monolithic"`` or ``"sddp"`` (one phase per stage).
    ``scenario_caps`` maps a generator name to its per-scenario, per-block
    availability [MW] (equal-probability scenarios, written as a
    ``GeneratorProfile`` over the generator's peak capacity).
    """
    scenarios = 1
    if scenario_caps:
        scenarios = len(next(iter(scenario_caps.values())))
    options: dict[str, Any] = {
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "method": method,
        "model_options": {
            "use_single_bus": len(case.buses) == 1,
            "scale_objective": 1,
            "demand_fail_cost": case.voll,
            **case.loss_options,
        },
    }
    if any(t.as_reservoir for t in case.terminals):
        options["model_options"]["spill_om_cost"] = 0
    if method == "sddp":
        options["sddp_options"] = {
            "cut_sharing_mode": "none",
            "max_iterations": 100,
            "min_iterations": 2,
            "convergence_tol": 1.0e-6,
            **(sddp_options or {}),
        }
    gens = []
    profiles: list[dict[str, Any]] = []
    for i, g in enumerate(case.gens):
        caps = case.per_block(g.cap)
        peak = max(caps) if caps else 0.0
        gj: dict[str, Any] = {
            "uid": i + 1,
            "name": g.name,
            "bus": g.bus,
            "gcost": g.gcost,
            "capacity": peak,
        }
        if scenario_caps and g.name in scenario_caps:
            sc = scenario_caps[g.name]
            prof = [_by_stage(case, [c / peak if peak else 0.0 for c in s]) for s in sc]
            profiles.append(
                {
                    "uid": len(profiles) + 1,
                    "name": f"{g.name}_prof",
                    "generator": g.name,
                    "profile": prof,
                }
            )
        elif any(c != peak for c in caps):
            gj["pmax"] = _by_stage(case, caps)
        gens.append(gj)
    demands: list[dict[str, Any]] = []
    for bus in case.buses:
        dem = case.demand_of(bus)
        if bus != "b1" and bus not in case.bus_demands:
            continue
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": "d1" if bus == "b1" else f"d_{bus}",
                "bus": bus,
                "lmax": _by_stage(case, dem),
                "capacity": max(dem),
            }
        )
    system: dict[str, Any] = {
        "name": case.name,
        "bus_array": [{"uid": i + 1, "name": b} for i, b in enumerate(case.buses)],
        "generator_array": gens,
        "demand_array": demands,
    }
    if case.lines:
        system["line_array"] = [
            {
                "uid": i + 1,
                "name": ln.name,
                "bus_a": ln.a,
                "bus_b": ln.b,
                "voltage": ln.kv,
                "resistance": ln.r,
                "reactance": ln.x,
                "tmax_ab": ln.tmax,
                "tmax_ba": ln.tmax,
                "capacity": ln.tmax,
            }
            for i, ln in enumerate(case.lines)
        ]
    if profiles:
        system["generator_profile_array"] = profiles
    lng = []
    for i, t in enumerate(case.terminals):
        if t.as_reservoir:
            _reservoir_twin(case, t, i + 1, system)
        else:
            lng.append(_terminal_json(case, t, i + 1))
    if lng:
        system["lng_terminal_array"] = lng
    _gas_json(case, system)
    _co2_json(case, system)
    return {
        "options": options,
        "simulation": _simulation(case, method, scenarios),
        "system": system,
    }
