# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build a gtopt planning from an 8pp1-dq41 system and its inflow history.

Element mapping (one bus, no network: the source systems have none):

========================  ==================================================
8pp1-dq41                 gtopt
========================  ==================================================
plant ``i``               ``Junction`` ``j_<name>`` (+ ``Reservoir``
                          ``rs_<name>`` when ``vol_max > vol_min``)
turbined flow ``q``       ``Turbine`` ``tb_<name>`` from ``j_<name>`` to the
                          junction of plant ``ito`` (none: leaves the system),
                          ``capacity = q_max`` [m3/s]
spill ``u``               ``Waterway`` ``sp_<name>`` to plant ``ito``, or
                          ``drain`` on the junction of a terminal plant
generation                ``Generator`` ``g_<name>`` (``capacity`` [MW], 0 $/MWh)
``produt * h(v, q+u)``    ``Turbine.production_factor`` = kappa(v_0)
                          [MW/(m3/s)]; with ``head_model = volume`` also a
                          one-segment ``ReservoirProductionFactor`` (slope
                          ``produt * cv1``), refreshed by gtopt at the
                          average volume of every SDDP solve
natural inflow            ``Flow`` ``in_<name>`` (incremental, m3/s), one
                          value per (scenario, month)
thermal ``c0+c1 P+c2 P2``  ``thermal_k`` generators: secant segments of the
                          quadratic, ``P`` in MW (the source uses p.u. of
                          100 MVA); ``c0`` is a constant left out of the LP
load ``pd * factors``     ``Demand`` ``load`` with a monthly ``lmax``
historical year           scenario + scene (probability 1/N) and an SDDP
                          aperture of every phase
========================  ==================================================

The tailrace term ``cq1 * (q + u)`` is evaluated at a fixed reference
outflow (``tailrace_flow``): gtopt's production factor depends on the
volume only.  The bilinear ``kappa(v) * q`` is linearised by gtopt
(``model_options.production_factor_mode``).
"""

from __future__ import annotations

import math

import calendar
import logging
import statistics
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.cli_flags import apply_spill_om_cost
from gtopt_shared.json_planning import build_json_item

from . import DATASET_DOI, PAPER_DOI
from .reader import HM3_PER_M3S_HOUR, AlmeidaSystem, InflowHistory, Plant

logger = logging.getLogger(__name__)

PHASE_MODES = ("monthly", "two-stage", "single")
HEAD_MODELS = ("volume", "fixed")
TAILRACE_FLOWS = ("mean", "zero", "qmax")
INFLOW_KINDS = ("natural", "incremental")
FIRST_STAGE_INFLOWS = ("mean", "scenario")
FINAL_VOLUMES = ("free", "initial")
NEGATIVE_INFLOWS = ("conserve", "clip", "keep")
METHODS = ("sddp", "monolithic")
PRODUCTION_FACTOR_MODES = ("iterative", "taylor", "fixed")

#: Base power of the per-unit thermal cost function [MW].
BASE_MVA = 100.0
#: Spill capacity of a terminal junction drain [m3/s] (effectively free).
DRAIN_CAPACITY = 1.0e6


@dataclass
class ConvertOptions:  # pylint: disable=too-many-instance-attributes
    """Conversion choices; the defaults are the clean gtopt formulation."""

    phases: str = "monthly"
    head_model: str = "volume"
    tailrace_flow: str = "mean"
    inflow_kind: str = "natural"
    negative_inflow: str = "conserve"
    first_stage_inflow: str = "mean"
    final_volume: str = "free"
    start_month: int = 5
    thermal_segments: int = 8
    max_scenarios: int | None = None
    method: str = "sddp"
    production_factor_mode: str | None = None
    scale_objective: float = 1000.0
    demand_fail_cost: float = 1000.0
    sddp_max_iterations: int = 100
    sddp_convergence_tol: float = 1e-4
    output_format: str = "csv"
    spill_om_cost: float = 0.001
    name: str | None = None

    def validate(self) -> None:
        """Raise ``ValueError`` on an invalid choice."""
        checks = (
            ("phases", self.phases, PHASE_MODES),
            ("head_model", self.head_model, HEAD_MODELS),
            ("tailrace_flow", self.tailrace_flow, TAILRACE_FLOWS),
            ("inflow_kind", self.inflow_kind, INFLOW_KINDS),
            ("negative_inflow", self.negative_inflow, NEGATIVE_INFLOWS),
            ("first_stage_inflow", self.first_stage_inflow, FIRST_STAGE_INFLOWS),
            ("final_volume", self.final_volume, FINAL_VOLUMES),
            ("method", self.method, METHODS),
        )
        for label, value, allowed in checks:
            if value not in allowed:
                raise ValueError(f"{label} must be one of {allowed}, not {value!r}")
        if (
            self.production_factor_mode is not None
            and self.production_factor_mode not in PRODUCTION_FACTOR_MODES
        ):
            raise ValueError(
                f"production_factor_mode must be one of {PRODUCTION_FACTOR_MODES}"
            )
        if not 1 <= self.start_month <= 12:
            raise ValueError("start_month must be in 1..12")
        if self.thermal_segments < 1:
            raise ValueError("thermal_segments must be >= 1")
        if self.max_scenarios is not None and self.max_scenarios < 1:
            raise ValueError("max_scenarios must be >= 1")
        if self.sddp_max_iterations < 1:
            raise ValueError("sddp_max_iterations must be >= 1")
        # NaN fails every comparison: test for the valid range, not the
        # invalid one
        positive = (
            ("scale_objective", self.scale_objective),
            ("sddp_convergence_tol", self.sddp_convergence_tol),
        )
        for label, number in positive:
            if not (math.isfinite(number) and number > 0.0):
                raise ValueError(f"{label} must be a finite number > 0, not {number}")
        non_negative = (
            ("demand_fail_cost", self.demand_fail_cost),
            ("spill_om_cost", self.spill_om_cost),
        )
        for label, number in non_negative:
            if not (math.isfinite(number) and number >= 0.0):
                raise ValueError(f"{label} must be a finite number >= 0, not {number}")


@dataclass
class Conversion:
    """Result of :func:`convert`: the planning and a provenance summary."""

    planning: dict[str, Any]
    summary: dict[str, Any] = field(default_factory=dict)


# --------------------------------------------------------------------------
# inflows
# --------------------------------------------------------------------------


def incremental_inflows(
    system: AlmeidaSystem,
    history: InflowHistory,
    kind: str,
    negative: str = "conserve",
    window_offset: int = 0,
) -> tuple[list[list[float]], int]:
    """Incremental inflow rows [m3/s] and the number of negative differences.

    ``natural`` (ONS *vazoes naturais*, the dataset's statement): the
    incremental inflow of a plant is its natural flow less the natural
    flows of the plants directly upstream.  Independent reconstructions of
    the natural flows make that difference negative in some months
    (Miranda < Nova Ponte in 80 of 238 months); *negative* decides:

    * ``conserve`` (default): negatives -> 0, and the positive months of
      the same 12-month window (windows start at row *window_offset*, the
      first month of a hydrological year) are scaled so the window keeps
      its volume ``max(0, sum of the raw differences)``;
    * ``clip``: negatives -> 0 (adds water: the window volume grows);
    * ``keep``: negatives kept (a forced withdrawal at the junction).

    ``incremental``: the columns are used as they are.
    """
    if history.num_plants != len(system.plants):
        raise ValueError(
            f"{system.name}: inflow file has {history.num_plants} columns, "
            f"the system {len(system.plants)} plants"
        )
    if negative not in NEGATIVE_INFLOWS:
        raise ValueError(
            f"negative must be one of {NEGATIVE_INFLOWS}, not {negative!r}"
        )
    rows = [list(r) for r in history.rows]
    if kind == "incremental":
        return rows, 0
    raw = [
        [
            r[p.index - 1] - sum(r[u - 1] for u in system.upstream(p.index))
            for p in system.plants
        ]
        for r in rows
    ]
    count = sum(1 for r in raw for v in r if v < 0.0)
    if negative == "keep":
        return raw, count
    out = [[max(0.0, v) for v in r] for r in raw]
    if negative == "clip":
        return out, count
    n = len(raw)
    starts = sorted({0, *range(window_offset % 12, n, 12)})
    for a, b in zip(starts, [*starts[1:], n], strict=True):
        for j in range(len(system.plants)):
            target = max(0.0, sum(raw[k][j] for k in range(a, b)))
            have = sum(out[k][j] for k in range(a, b))
            if have > 0.0 and abs(have - target) > 1e-12 * have:
                factor = target / have
                for k in range(a, b):
                    out[k][j] *= factor
    return out, count


def total_mean_flow(system: AlmeidaSystem, incr: list[list[float]]) -> dict[int, float]:
    """Long-term mean total (natural) flow at each plant [m3/s]."""
    mean = {
        p.index: statistics.fmean(r[p.index - 1] for r in incr) for p in system.plants
    }
    total: dict[int, float] = {}

    def acc(i: int) -> float:
        if i not in total:
            total[i] = mean[i] + sum(acc(u) for u in system.upstream(i))
        return total[i]

    for p in system.plants:
        acc(p.index)
    return total


def hydrological_years(
    history: InflowHistory, incr: list[list[float]], start_month: int
) -> tuple[list[list[list[float]]], list[int | None]]:
    """Split rows into complete 12-month years starting at *start_month*.

    Returns ``(years, labels)``: ``years[y][m][plant]`` and the calendar
    year of each first month (``None`` when the file names no period).
    """
    first = history.first_month or start_month
    offset = (start_month - first) % 12
    years: list[list[list[float]]] = []
    labels: list[int | None] = []
    k = offset
    while k + 12 <= len(incr):
        years.append(incr[k : k + 12])
        if history.first_year is not None:
            labels.append(history.first_year + (first - 1 + k) // 12)
        else:
            labels.append(None)
        k += 12
    if not years:
        raise ValueError("the inflow history holds no complete 12-month year")
    if history.first_month is None:
        logger.warning(
            "inflow file names no first month: row 1 taken as month %d", start_month
        )
    return years, labels


# --------------------------------------------------------------------------
# hydro helpers
# --------------------------------------------------------------------------


def reference_outflow(plant: Plant, mode: str, mean_total: float) -> float:
    """Outflow [m3/s] at which the tailrace elevation is evaluated."""
    if mode == "zero":
        return 0.0
    if mode == "qmax":
        return plant.qmax
    return mean_total


def downstream_chain(system: AlmeidaSystem, index: int) -> list[int]:
    """Plant *index* and every plant its water reaches."""
    chain: list[int] = []
    cur: int | None = index
    while cur is not None:
        chain.append(cur)
        cur = system.plant(cur).downstream
    return chain


def thermal_segments(
    system: AlmeidaSystem, pmax: float, count: int
) -> list[tuple[float, float]]:
    """``(capacity MW, cost $/MWh)`` secants of ``c1 P + c2 P^2`` (P in p.u.)."""
    width = pmax / count
    out: list[tuple[float, float]] = []
    for k in range(count):
        a, b = k * width, (k + 1) * width
        slope = system.c1 / BASE_MVA + system.c2 * (a + b) / BASE_MVA**2
        out.append((width, slope))
    return out


def stage_hours(start_month: int) -> list[float]:
    """Hours of the 12 months from *start_month* (non-leap year)."""
    months = [(start_month - 1 + k) % 12 + 1 for k in range(12)]
    return [24.0 * calendar.monthrange(2001, m)[1] for m in months]


# --------------------------------------------------------------------------
# planning
# --------------------------------------------------------------------------


def _simulation(
    n_scen: int, hours: list[float], phases: str, labels: list[int | None]
) -> dict[str, Any]:
    prob = 1.0 / n_scen
    blocks = [{"uid": k + 1, "duration": h} for k, h in enumerate(hours)]
    stages = [{"uid": k + 1, "first_block": k, "count_block": 1} for k in range(12)]
    scenarios = []
    for s in range(n_scen):
        label = labels[s]
        scenarios.append(
            {
                "uid": s + 1,
                "name": f"y{label}" if label is not None else f"s{s + 1}",
                "probability_factor": prob,
            }
        )
    scenes = [
        {
            "uid": s + 1,
            "name": scenarios[s]["name"],
            "first_scenario": s,
            "count_scenario": 1,
        }
        for s in range(n_scen)
    ]
    apertures = [
        {"uid": s + 1, "source_scenario": s + 1, "probability_factor": prob}
        for s in range(n_scen)
    ]
    ap_uids = [s + 1 for s in range(n_scen)]
    phase_array: list[dict[str, Any]]
    if phases == "single":
        phase_array = [{"uid": 1, "first_stage": 0, "count_stage": 12}]
    elif phases == "monthly":
        phase_array = [
            {"uid": k + 1, "first_stage": k, "count_stage": 1, "apertures": ap_uids}
            for k in range(12)
        ]
    else:
        phase_array = [
            {"uid": 1, "first_stage": 0, "count_stage": 1, "apertures": ap_uids},
            {"uid": 2, "first_stage": 1, "count_stage": 11, "apertures": ap_uids},
        ]
    return {
        "block_array": blocks,
        "stage_array": stages,
        "scenario_array": scenarios,
        "scene_array": scenes,
        "phase_array": phase_array,
        "aperture_array": apertures,
    }


def convert(  # pylint: disable=too-many-locals,too-many-statements
    system: AlmeidaSystem, history: InflowHistory, opts: ConvertOptions | None = None
) -> Conversion:
    """Build the gtopt planning (see the module docstring)."""
    opts = opts or ConvertOptions()
    opts.validate()
    # A monolithic run solves its phases one after the other (myopic):
    # the whole year is one phase so the LP sees all 12 months.
    phases = "single" if opts.method == "monolithic" else opts.phases
    if opts.method == "sddp" and phases == "single":
        raise ValueError(
            "phases 'single' is the monolithic layout; SDDP needs "
            "'monthly' or 'two-stage'"
        )
    offset = (opts.start_month - (history.first_month or opts.start_month)) % 12
    incr, negatives = incremental_inflows(
        system, history, opts.inflow_kind, opts.negative_inflow, offset
    )
    if negatives:
        logger.warning(
            "%s: %d negative incremental inflow(s) (natural flow below the "
            "upstream natural flow): --negative-inflow %s",
            system.name,
            negatives,
            opts.negative_inflow,
        )
    years, labels = hydrological_years(history, incr, opts.start_month)
    if opts.max_scenarios is not None:
        years, labels = years[: opts.max_scenarios], labels[: opts.max_scenarios]
    n_scen = len(years)
    if len(system.factors) != 12:
        raise ValueError(
            f"{system.name}: factors has {len(system.factors)} values, not 12"
        )
    hours = stage_hours(opts.start_month)
    mean_total = total_mean_flow(system, incr)
    first_mean = [
        statistics.fmean(y[0][j] for y in years) for j in range(len(system.plants))
    ]

    kappa_ref: dict[int, float] = {}
    q_ref: dict[int, float] = {}
    for p in system.plants:
        q_ref[p.index] = reference_outflow(p, opts.tailrace_flow, mean_total[p.index])
        kappa_ref[p.index] = p.production_factor(p.v0, q_ref[p.index])

    junctions: list[dict[str, Any]] = []
    reservoirs: list[dict[str, Any]] = []
    turbines: list[dict[str, Any]] = []
    waterways: list[dict[str, Any]] = []
    flows: list[dict[str, Any]] = []
    generators: list[dict[str, Any]] = []
    rpfs: list[dict[str, Any]] = []

    for p in system.plants:
        jname = f"j_{p.name}"
        down = system.plant(p.downstream).name if p.downstream is not None else None
        junctions.append(
            build_json_item(
                uid=p.index,
                name=jname,
                drain=True if down is None else None,
                drain_capacity=DRAIN_CAPACITY if down is None else None,
            )
        )
        if down is not None:
            waterways.append(
                {
                    "uid": len(waterways) + 1,
                    "name": f"sp_{p.name}",
                    "junction_a": jname,
                    "junction_b": f"j_{down}",
                    "fmin": 0.0,
                }
            )
        generators.append(
            {"uid": p.index, "name": f"g_{p.name}", "bus": "b1", "gcost": 0.0,
             "capacity": p.capacity}
        )  # fmt: skip
        turbines.append(
            build_json_item(
                uid=p.index,
                name=f"tb_{p.name}",
                junction_a=jname,
                junction_b=f"j_{down}" if down is not None else None,
                generator=f"g_{p.name}",
                production_factor=round(kappa_ref[p.index], 9),
                capacity=round(p.qmax, 6),
            )
        )
        if p.has_storage:
            eef = sum(kappa_ref[i] for i in downstream_chain(system, p.index))
            res = build_json_item(
                uid=len(reservoirs) + 1,
                name=f"rs_{p.name}",
                junction=jname,
                capacity=p.vmax,
                emin=p.vmin,
                emax=p.vmax,
                eini=p.v0,
                efin=p.v0 if opts.final_volume == "initial" else None,
                flow_conversion_rate=HM3_PER_M3S_HOUR,
                energy_equivalent_factor=round(eef / HM3_PER_M3S_HOUR, 6),
                use_state_variable=True,
            )
            reservoirs.append(res)
            if opts.head_model == "volume" and p.cv1 != 0.0:
                rpfs.append(
                    {
                        "uid": len(rpfs) + 1,
                        "name": f"pf_{p.name}",
                        "turbine": f"tb_{p.name}",
                        "reservoir": f"rs_{p.name}",
                        "mean_production_factor": round(kappa_ref[p.index], 9),
                        "segments": [
                            {
                                "volume": p.vmax,
                                "slope": p.produt * p.cv1,
                                "constant": round(
                                    p.production_factor(p.vmax, q_ref[p.index]), 9
                                ),
                            }
                        ],
                    }
                )
        j = p.index - 1
        disch: list[list[list[float]]] = []
        for y in years:
            months = []
            for m in range(12):
                value = (
                    first_mean[j]
                    if m == 0 and opts.first_stage_inflow == "mean"
                    else y[m][j]
                )
                months.append([round(value, 6)])
            disch.append(months)
        flows.append(
            {"uid": p.index, "name": f"in_{p.name}", "junction": jname,
             "direction": 1, "discharge": disch}
        )  # fmt: skip

    loads = [system.pd * f for f in system.factors]
    pmax_thermal = max(loads)
    for k, (cap, cost) in enumerate(
        thermal_segments(system, pmax_thermal, opts.thermal_segments), start=1
    ):
        generators.append(
            {
                "uid": len(system.plants) + k,
                "name": f"thermal_{k}",
                "bus": "b1",
                "gcost": round(cost, 9),
                "capacity": round(cap, 6),
            }
        )

    model_options: dict[str, Any] = {
        "use_single_bus": True,
        "scale_objective": opts.scale_objective,
        "demand_fail_cost": opts.demand_fail_cost,
    }
    apply_spill_om_cost(model_options, opts.spill_om_cost)
    if opts.production_factor_mode is not None:
        model_options["production_factor_mode"] = opts.production_factor_mode
    options: dict[str, Any] = {
        "method": opts.method,
        "annual_discount_rate": 0.0,
        "output_format": opts.output_format,
        "model_options": model_options,
        "sddp_options": {
            "cut_sharing_mode": "none",
            "max_iterations": opts.sddp_max_iterations,
            "convergence_tol": opts.sddp_convergence_tol,
        },
    }
    if opts.method == "sddp" and phases == "monthly":
        # Every phase's apertures overwrite the inflows of every scene, so
        # the scenes share one future: let them share cuts.  With "none"
        # each historical year refines the cost-to-go only along its own
        # path and the lower bound stalls far below the policy value.
        # "exchangeable" never refuses: gtopt splits the groups itself when
        # a re-linearised head (iterative / taylor kappa) makes the scenes'
        # LPs differ.
        options["sddp_options"]["cut_sharing_mode"] = "exchangeable"
    if opts.output_format == "csv":
        options["output_compression"] = "uncompressed"

    system_json: dict[str, Any] = {
        "name": opts.name or system.name,
        "bus_array": [{"uid": 1, "name": "b1"}],
        "demand_array": [
            {
                "uid": 1,
                "name": "load",
                "bus": "b1",
                "lmax": [[round(v, 6)] for v in loads],
            }
        ],
        "generator_array": generators,
        "junction_array": junctions,
        "waterway_array": waterways,
        "reservoir_array": reservoirs,
        "turbine_array": turbines,
        "flow_array": flows,
    }
    if rpfs:
        system_json["reservoir_production_factor_array"] = rpfs
    if not waterways:
        del system_json["waterway_array"]
    if not reservoirs:
        del system_json["reservoir_array"]

    planning = {
        "options": options,
        "simulation": _simulation(n_scen, hours, phases, labels),
        "system": system_json,
    }
    summary = {
        "source": {
            "dataset_doi": DATASET_DOI,
            "paper_doi": PAPER_DOI,
            "system": system.name,
            "license": "CC BY 4.0",
        },
        "options": {k: v for k, v in vars(opts).items() if v is not None},
        "plants": [
            {
                "name": p.name,
                "downstream": system.plant(p.downstream).name if p.downstream else None,
                "storage": p.has_storage,
                "tailrace_outflow_m3s": round(q_ref[p.index], 3),
                "production_factor_mw_per_m3s": round(kappa_ref[p.index], 6),
                "head_m": round(p.head(p.v0, q_ref[p.index]), 3),
            }
            for p in system.plants
        ],
        "scenarios": n_scen,
        "scenario_first_years": labels,
        "negative_incremental_inflows": negatives,
        "thermal_pmax_mw": pmax_thermal,
        "thermal_constant_cost_usd": system.c0 * sum(hours),
        "notes": list(system.notes) + list(history.notes),
    }
    return Conversion(planning=planning, summary=summary)
