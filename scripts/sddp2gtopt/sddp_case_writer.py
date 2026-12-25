"""Write a :class:`~sddp2gtopt.sddp_case.SddpBlockCase` as a gtopt planning.

Output layout (``input_format = parquet``, long ``[scenario,] stage,
[block,] uid, value`` tables)::

    <out>/<name>.json
    <out>/Generator/{pmax,pmin,pmin_fcost,gcost}.parquet
    <out>/GeneratorProfile/profile.parquet      # scenario × stage × block
    <out>/Demand/lmax.parquet
    <out>/Flow/discharge.parquet                # scenario × stage
    <out>/Line/{active,tmax_ab,tmax_ba}.parquet
    <out>/Reservoir/{emax,soft_emin}.parquet
    <out>/Waterway/{fmin,fmax}.parquet
    <out>/Turbine/{production_factor,capacity}.parquet

Model mapping (one PSR element → gtopt elements):

* **Thermal** → ``Generator`` (``gcost`` = ``CEsp1 × fuel cost + CVaria``,
  ``pmax`` = ``GerMax`` × maintenance × (1 − ``Teif``)(1 − ``Ih``) × (1 −
  individual reserve), ``pmin`` = ``GerMin`` for must-run units, soft
  floors from ``gmme``/``rgme`` via ``pmin_fcost``).
* **Hydro** → ``Junction`` (+ ``Reservoir`` when ``VMax > VMin``), a
  ``Turbine`` to the ``TAA`` plant (a ``Waterway`` for zero-power intakes),
  a spill ``Waterway`` to the ``VAA`` plant (or a junction drain),
  for a reservoir a spillway ``vt_<plant>`` (overflow that bypasses the
  total-outflow caps and leaves the system, see ``spill_destination``),
  an inflow ``Flow`` from the plant's gauging station, an irrigation
  withdrawal ``Waterway`` and — when a minimum total outflow applies — an
  outlet ``Waterway`` with a soft ``fmin`` feeding an outlet junction.
* **Renewable** → ``Generator`` + ``GeneratorProfile`` (per-scenario
  block profile).
* **Circuit** → ``Line`` (R/X converted from % on 100 MVA to Ω at the
  higher end voltage; R is always written, PWL losses when the study
  enables them, else ``model_options.use_line_losses = false``).
* **Demand** → one ``Demand`` per bus; ``deficit_segments="all"`` sets
  the native ``model_options.demand_fail_segments`` curve, while
  ``deficit_segments="split"``
  and a multi-segment ``Costo Deficit`` curve, one ``<demand>_deficit<k>``
  sibling per segment (``lmax`` = segment depth x demand, the last segment
  taking the rest; ``fcost`` = segment cost), see
  :mod:`gtopt_shared.demand_tiers`.
"""

from __future__ import annotations

import csv
import logging
from itertools import pairwise
from pathlib import Path
from typing import Any

from gtopt_shared.aperture_order import order_wettest_first
from gtopt_shared.cli_flags import apply_spill_om_cost
from gtopt_shared.demand_tiers import (
    fail_segments,
    pct_fractions,
    tier_name,
    tier_uid,
    tier_uid_offset,
)
from gtopt_shared.json_planning import build_json_item, write_planning
from gtopt_shared.line_ties import DEFAULT_COUPLER_MODE, declare_ties
from gtopt_shared.scene_exchange import apply_exchange_groups

from .gtopt_writer import _build_boundary_cut_csv
from .sddp_case import (
    HM3_PER_M3S_H,
    Grid,
    SddpBlockCase,
    SddpHydro,
    accumulated_production_factor,
)
from .sddp_dat_parsers import SddpControl
from .xm_water_values import MWH_PER_HM3_PER_PF, XmWaterValues

#: ``--aperture-order`` values: ``wettest`` (default) sorts each phase's
#: apertures by its inflow energy, wettest first (as ``plp2gtopt`` does), so
#: ``num_apertures = N`` keeps the N wettest; ``stratified`` is the dry-to-
#: wet spread of :func:`_stratified_apertures`; ``uid`` writes no per-phase
#: list (gtopt uses ``aperture_array``, i.e. scenario order).
APERTURE_ORDERS = ("wettest", "stratified", "uid")
DEFAULT_APERTURE_ORDER = "wettest"

logger = logging.getLogger(__name__)

#: Below this usable storage ``VMax - VMin`` [hm3] a plant is an intake pond
#: (run-of-river): its spill stays the river (``s_`` to ``VAA``).
DEFAULT_POND_HM3 = 5.0
#: Spillway capacity sources: ``source`` = the published capacity of the
#: dam (``data/*_spillway_capacity.csv``) else the default; ``default`` =
#: the default for every reservoir; ``none`` = uncapped.
SPILLWAY_CAPACITIES = ("source", "default", "none")
#: Default spillway capacity [m3/s] when no published value is known
#: (Chile's 6000 m3/s legal reference; no Peruvian equivalent was found).
DEFAULT_SPILLWAY_CAPACITY = 6000.0
_SPILLWAY_DATA = Path(__file__).parent / "data"


def load_spillway_capacities(data_dir: Path = _SPILLWAY_DATA) -> dict[str, float]:
    """Published spillway capacities [m3/s] by PSR plant name.

    Every ``*_spillway_capacity.csv`` in ``data_dir`` (columns ``plant``,
    ``capacity_m3s``, ``source_url``, ``note``).
    """
    caps: dict[str, float] = {}
    for path in sorted(data_dir.glob("*_spillway_capacity.csv")):
        with path.open(encoding="utf-8", newline="") as f:
            for row in csv.DictReader(f):
                caps[row["plant"].strip()] = float(row["capacity_m3s"])
    return caps


_FLOW_CONVERSION_RATE = HM3_PER_M3S_H
_UNLIMITED_FLOW = 99999.0


def _ref(name: str) -> str:
    return name.strip().replace(" ", "_")


class _TableSink:
    """Collect long-format rows per ``(class, field)`` and write Parquet."""

    def __init__(self) -> None:
        self.rows: dict[tuple[str, str], dict[str, list[Any]]] = {}

    def add_tb(self, cls: str, fld: str, uid: int, grid: Grid) -> str:
        tab = self.rows.setdefault(
            (cls, fld), {"stage": [], "block": [], "uid": [], "value": []}
        )
        for s, row in enumerate(grid):
            for b, v in enumerate(row):
                tab["stage"].append(s + 1)
                tab["block"].append(s * len(row) + b + 1)  # global block uid
                tab["uid"].append(uid)
                tab["value"].append(float(v))
        return fld

    def add_t(self, cls: str, fld: str, uid: int, values: list[float]) -> str:
        tab = self.rows.setdefault((cls, fld), {"stage": [], "uid": [], "value": []})
        for s, v in enumerate(values):
            tab["stage"].append(s + 1)
            tab["uid"].append(uid)
            tab["value"].append(float(v))
        return fld

    def add_stb(
        self, cls: str, fld: str, uid: int, cube: list[Grid], scenarios: list[int]
    ) -> str:
        tab = self.rows.setdefault(
            (cls, fld),
            {"scenario": [], "stage": [], "block": [], "uid": [], "value": []},
        )
        for scn, grid in zip(scenarios, cube):
            for s, row in enumerate(grid):
                for b, v in enumerate(row):
                    tab["scenario"].append(scn)
                    tab["stage"].append(s + 1)
                    tab["block"].append(s * len(row) + b + 1)
                    tab["uid"].append(uid)
                    tab["value"].append(float(v))
        return fld

    def write(self, root: Path, compression: str = "zstd") -> list[Path]:
        import pandas as pd  # pylint: disable=import-outside-toplevel

        written: list[Path] = []
        for (cls, fld), cols in sorted(self.rows.items()):
            df = pd.DataFrame(cols)
            for c in df.columns:
                if c != "value":
                    df[c] = df[c].astype("int32")
            # Activation flags (``active``) are int32 IntBool schedules.
            df["value"] = df["value"].astype("int32" if fld == "active" else "float64")
            out = root / cls / f"{fld}.parquet"
            out.parent.mkdir(parents=True, exist_ok=True)
            df.to_parquet(out, index=False, compression=compression)
            written.append(out)
        return written


def _const(grid: Grid) -> float | None:
    flat = [v for row in grid for v in row]
    if flat and all(abs(v - flat[0]) < 1e-9 for v in flat):
        return flat[0]
    return None


def _const_list(values: list[float]) -> float | None:
    if values and all(abs(v - values[0]) < 1e-9 for v in values):
        return values[0]
    return None


def _tb_field(
    sink: _TableSink, cls: str, fld: str, uid: int, grid: Grid
) -> float | str:
    c = _const(grid)
    return c if c is not None else sink.add_tb(cls, fld, uid, grid)


def _t_as_tb(values: list[float], nb: int) -> Grid:
    return [[v] * nb for v in values]


def _min_turbine_grid(h: SddpHydro, nb: int, turbine: bool) -> Grid | None:
    """``[stage][block]`` minimum turbined flow [m³/s] of ``h`` (``QMin``).

    With a turbine the flow is also capped at the generator's available
    power over the production factor (``pmax / fp``): ``power = fp·flow``,
    so a larger floor would force more power than the unit can give in a
    block with derating or maintenance.  ``None`` when there is no minimum.
    """
    if not any(v > 0 for v in h.min_turbine):
        return None
    grid: Grid = []
    for s, q in enumerate(h.min_turbine):
        row = [q] * nb
        if turbine:
            f = h.fp[s] if s < len(h.fp) else 0.0
            pm = h.pmax[s] if s < len(h.pmax) else []
            row = [
                min(q, pm[b] / f) if f > 0 and b < len(pm) else 0.0 for b in range(nb)
            ]
        grid.append(row)
    return grid


def _resolve_downstream(
    code: int | None, bypass: dict[int, int | None], active: set[int]
) -> int | None:
    """Follow a downstream code past plants not modelled (never in service
    in the horizon): their water continues along ``bypass`` (their ``VAA``,
    else ``TAA``) until a modelled plant; ``None`` = leaves the system."""
    seen: set[int] = set()
    while code and code not in active and code not in seen:
        seen.add(code)
        code = bypass.get(code)
    return code if code in active else None


def deficit_tiers(ctl: SddpControl, mode: str) -> list[tuple[float, float]] | None:
    """Return ``(fraction, cost)`` per deficit segment, or ``None``.

    ``None`` (single demand at ``ctl.deficit_cost``) unless *mode* is
    ``"all"`` / ``"split"`` and ``sddp.dat`` lists two or more segments.  The ``%``
    depths are shares of each demand (the curve is study-wide, the
    same for every bus and stage); the last segment takes whatever the
    others leave (:func:`gtopt_shared.demand_tiers.pct_fractions`).
    """
    segs = ctl.deficit_segments
    if mode not in ("all", "split") or len(segs) < 2:
        return None
    try:
        fracs = pct_fractions([p for p, _ in segs])
    except ValueError as exc:
        logger.warning(
            "deficit-segments: %s; keeping the first-segment demand_fail_cost", exc
        )
        return None
    if abs(sum(p for p, _ in segs) - 100.0) > 1e-6:
        logger.warning(
            "deficit-segments: depths %s sum to %g %%, not 100 %%; the last "
            "segment covers the remaining %.4g %% of each demand",
            [p for p, _ in segs],
            sum(p for p, _ in segs),
            100.0 * fracs[-1],
        )
    tiers = [(f, float(c)) for f, (_, c) in zip(fracs, segs)]
    logger.info(
        "deficit-segments: %s",
        ", ".join(f"{100.0 * f:.4g}%@{c:g}" for f, c in tiers),
    )
    return tiers


def _bus_names(case: SddpBlockCase) -> dict[int, str]:
    out: dict[int, str] = {}
    used: set[str] = set()
    for num, raw in sorted(case.buses.items()):
        name = _ref(raw) or f"b{num}"
        if name in used:
            name = f"{name}_{num}"
        used.add(name)
        out[num] = name
    return out


def build_sddp_planning(  # pylint: disable=too-many-arguments
    case: SddpBlockCase,
    *,
    name: str,
    method: str = "sddp",
    deficit_segments: str = "first",
    coupler_mode: str = DEFAULT_COUPLER_MODE,
    spillway: bool = True,
    spill_destination: str = "sink",
    spill_cost: str = "none",
    pond_hm3: float = DEFAULT_POND_HM3,
    spillway_capacity: str = "source",
    spillway_default: float = DEFAULT_SPILLWAY_CAPACITY,
    spillway_capacities: dict[str, float] | None = None,
    water_values: XmWaterValues | None = None,
    spill_om_cost: float | None = None,
    aperture_order: str = DEFAULT_APERTURE_ORDER,
) -> tuple[dict[str, Any], _TableSink]:
    """Assemble the gtopt planning dict + the Parquet tables to write.

    ``spillway`` / ``spill_destination``: see :func:`_build_water_network`.

    ``aperture_order``: per-phase ``Phase.apertures`` order, see
    :data:`APERTURE_ORDERS` and :func:`_phase_apertures`.

    ``water_values`` (``--water-values-from``) adds a single boundary cut on
    the reservoir end volumes (FutureCost ``boundary_cuts.csv``, returned
    under the private key ``_boundary_cuts``), see :func:`_xm_boundary_cut`.
    """
    if aperture_order not in APERTURE_ORDERS:
        raise ValueError(
            f"aperture_order must be one of {APERTURE_ORDERS}, got {aperture_order!r}"
        )
    sink = _TableSink()
    ctl = case.control
    nb = case.num_blocks
    ns = len(case.stages)
    bus_name = _bus_names(case)

    # ── simulation ─────────────────────────────────────────────────────────
    block_array: list[dict[str, Any]] = []
    stage_array: list[dict[str, Any]] = []
    for s, st in enumerate(case.stages):
        for b, dur in enumerate(st.durations):
            block_array.append({"uid": s * nb + b + 1, "duration": dur})
        stage_array.append(
            {
                "uid": s + 1,
                "name": st.label,
                "first_block": s * nb,
                "count_block": nb,
                "active": 1,
            }
        )
    nscn = len(case.scenarios)
    prob = 1.0 / nscn
    scenario_array = [
        {
            "uid": scn,
            "name": f"hydro_{case.hydro_years[i]}" if case.hydro_years else f"s{scn}",
            "probability_factor": prob,
        }
        for i, scn in enumerate(case.scenarios)
    ]
    simulation: dict[str, Any] = {
        "annual_discount_rate": ctl.discount_rate,
        "block_array": block_array,
        "stage_array": stage_array,
        "scenario_array": scenario_array,
    }
    phase_array: list[dict[str, Any]] = []
    if ns > 1 and method == "monolithic":
        # One phase over the whole horizon: gtopt's monolithic method solves
        # a multi-phase case phase by phase (myopic, no future value), so a
        # phase per stage would not be the single full-horizon LP asked for.
        simulation["scene_array"] = [
            {"uid": i + 1, "first_scenario": i, "count_scenario": 1}
            for i in range(nscn)
        ]
    elif ns > 1:
        phase_array = [
            {"uid": s + 1, "first_stage": s, "count_stage": 1} for s in range(ns)
        ]
        simulation["phase_array"] = phase_array
        simulation["scene_array"] = [
            {"uid": i + 1, "first_scenario": i, "count_scenario": 1}
            for i in range(nscn)
        ]
        simulation["aperture_array"] = [
            {"uid": i + 1, "source_scenario": scn, "probability_factor": prob}
            for i, scn in enumerate(case.scenarios)
        ]

    # ── network ────────────────────────────────────────────────────────────
    bus_array = []
    for num in sorted(case.buses):
        entry: dict[str, Any] = {"uid": num, "name": bus_name[num]}
        kv = case.bus_kv.get(num, 0.0)
        if kv > 0:
            entry["voltage"] = kv
        bus_array.append(entry)

    line_array: list[dict[str, Any]] = []
    for uid, ln in enumerate(case.lines, start=1):
        tmax = [t if t > 0 else _UNLIMITED_FLOW for t in ln.tmax]
        tgrid = _t_as_tb(tmax, nb)
        item: dict[str, Any] = {
            "uid": uid,
            "name": f"{ln.name}_{ln.code}",
            "bus_a": bus_name[ln.from_bus],
            "bus_b": bus_name[ln.to_bus],
            "voltage": ln.voltage,
            "reactance": ln.reactance,
        }
        # R is physical data: always kept, so a later level / run can turn
        # the losses on (``use_line_losses``); the study's PSR loss flag
        # only decides the default below.
        if ln.resistance > 0:
            item["resistance"] = ln.resistance
        item["tmax_ab"] = _tb_field(sink, "Line", "tmax_ab", uid, tgrid)
        item["tmax_ba"] = _tb_field(sink, "Line", "tmax_ba", uid, tgrid)
        if not all(ln.active):
            item["active"] = sink.add_t(
                "Line", "active", uid, [1.0 if a else 0.0 for a in ln.active]
            )
        line_array.append(item)
    # Bus couplers / bus sections with a placeholder reactance become
    # explicit zero-impedance ties (``--coupler-mode tie``, default).
    declare_ties(line_array, bus_array, mode=coupler_mode)

    # ── generators ─────────────────────────────────────────────────────────
    gen_array: list[dict[str, Any]] = []
    used_names: set[str] = set()

    def gname(raw: str, code: int, kind: str) -> str:
        nm = _ref(raw) or f"{kind}{code}"
        if nm in used_names:
            nm = f"{nm}_{kind}{code}"
        used_names.add(nm)
        return nm

    guid = 1
    deficit = ctl.deficit_cost
    thermal_gen: dict[int, str] = {}
    for t in case.thermals:
        pmin = t.pmin
        if t.pmin_soft is not None:
            # Soft floor: max(must-run pmin, soft floor), penalised at the
            # deficit cost (PSR "automatic" penalty) so a dry series stays
            # feasible.
            pmin = [
                [max(a, b) for a, b in zip(r1, r2)]
                for r1, r2 in zip(t.pmin, t.pmin_soft)
            ]
        gcost_c = _const_list(t.gcost)
        item = {
            "uid": guid,
            "name": gname(t.name, t.code, "t"),
            "type": "thermal",
            "bus": bus_name[t.bus],
            "capacity": t.capacity,
            "pmax": _tb_field(sink, "Generator", "pmax", guid, t.pmax),
            "pmin": _tb_field(sink, "Generator", "pmin", guid, pmin),
            "gcost": (
                gcost_c
                if gcost_c is not None
                else sink.add_tb("Generator", "gcost", guid, _t_as_tb(t.gcost, nb))
            ),
        }
        if t.pmin_soft is not None:
            item["pmin_fcost"] = deficit
        gen_array.append(item)
        thermal_gen[t.code] = item["name"]
        guid += 1

    hydro_gen: dict[int, str] = {}
    no_fp: list[str] = []
    for h in case.hydros:
        if h.bus is None or h.bus not in bus_name or max(h.pot) <= 0:
            continue
        if not h.fp or max(h.fp) <= 0:
            # PSR output = min(Pot, fp × turbined flow) = 0: a generator
            # here would be free capacity with no water behind it.
            no_fp.append(h.name)
            continue
        nm = gname(h.name, h.code, "h")
        item = {
            "uid": guid,
            "name": nm,
            "type": "hydro",
            "bus": bus_name[h.bus],
            "capacity": max(h.pot),
            "pmax": _tb_field(sink, "Generator", "pmax", guid, h.pmax),
            "gcost": _hydro_gcost(sink, guid, h.om_cost, nb),
        }
        if h.pmin_soft is not None:
            item["pmin"] = _tb_field(sink, "Generator", "pmin", guid, h.pmin_soft)
            item["pmin_fcost"] = deficit
        gen_array.append(item)
        hydro_gen[h.code] = nm
        guid += 1
    if no_fp:
        case.skipped.append(
            f"hydro: {len(no_fp)} plant(s) with production factor 0 (FPMed) "
            f"generate nothing in PSR: no generator, the water still flows: "
            f"{', '.join(no_fp)}"
        )

    profile_array: list[dict[str, Any]] = []
    tech = {
        0: "renewable",
        1: "wind",
        2: "solar",
        3: "biomass",
        4: "small_hydro",
        5: "csp",
    }
    for r in case.renewables:
        if r.bus not in bus_name:
            continue
        nm = gname(r.name, r.code, "r")
        gen_array.append(
            {
                "uid": guid,
                "name": nm,
                "type": tech.get(r.tech, "renewable"),
                "bus": bus_name[r.bus],
                "capacity": max(r.capacity),
                "pmax": _tb_field(
                    sink, "Generator", "pmax", guid, _t_as_tb(r.capacity, nb)
                ),
                "gcost": r.om_cost,
            }
        )
        cube = case.profiles.get(r.station)
        if cube is not None:
            profile_array.append(
                {
                    "uid": len(profile_array) + 1,
                    "name": f"pf_{nm}",
                    "generator": nm,
                    "profile": sink.add_stb(
                        "GeneratorProfile",
                        "profile",
                        len(profile_array) + 1,
                        cube,
                        case.scenarios,
                    ),
                }
            )
        guid += 1

    battery_array = [
        {
            "uid": i + 1,
            "name": _ref(bt.name),
            "bus": bus_name[bt.bus],
            "input_efficiency": bt.eff_charge,
            "output_efficiency": bt.eff_discharge,
            "emin": bt.emin,
            "emax": bt.emax,
            "eini": bt.eini,
            "capacity": bt.emax,
            "pmax_charge": bt.pmax,
            "pmax_discharge": bt.pmax,
        }
        for i, bt in enumerate(case.batteries)
        if bt.bus in bus_name
    ]

    # ── demand ─────────────────────────────────────────────────────────────
    demand_array = []
    demand_buses = sorted(b for b in case.demands if b in bus_name)
    tiers = deficit_tiers(ctl, deficit_segments)
    offset = tier_uid_offset(len(demand_buses))
    for duid, bus in enumerate(demand_buses, 1):
        if tiers is None or deficit_segments == "all":
            # ``all``: one demand per bus; the curve rides on the global
            # ``model_options.demand_fail_segments`` set below.
            demand_array.append(
                {
                    "uid": duid,
                    "name": f"d_{bus_name[bus]}",
                    "bus": bus_name[bus],
                    "lmax": _tb_field(sink, "Demand", "lmax", duid, case.demands[bus]),
                }
            )
            continue
        # --deficit-segments split: one sibling per deficit segment.
        for k, (frac, cost) in enumerate(tiers, 1):
            uid = tier_uid(duid, k, offset)
            grid = [[v * frac for v in row] for row in case.demands[bus]]
            demand_array.append(
                {
                    "uid": uid,
                    "name": tier_name(f"d_{bus_name[bus]}", k, "deficit"),
                    "bus": bus_name[bus],
                    "lmax": _tb_field(sink, "Demand", "lmax", uid, grid),
                    # The cheapest segment is the global VOLL.
                    **({"fcost": cost} if cost != deficit else {}),
                }
            )

    # Per-phase aperture order (needs the emitted turbines for the energy).
    for k, phase in enumerate(phase_array):
        order = _phase_apertures(case, hydro_gen, k, aperture_order)
        if order is not None:
            phase["apertures"] = order

    # ── hydro network ──────────────────────────────────────────────────────
    water = _build_water_network(
        case,
        sink,
        hydro_gen,
        spillway=spillway,
        spill_destination=spill_destination,
        spill_cost=spill_cost,
        pond_hm3=pond_hm3,
        spillway_capacity=spillway_capacity,
        spillway_default=spillway_default,
        spillway_capacities=spillway_capacities,
    )

    system: dict[str, Any] = {
        "name": name,
        "bus_array": bus_array,
        "generator_array": gen_array,
        "demand_array": demand_array,
        "line_array": line_array,
    }
    uc_array = _sum_limit_constraints(case)
    uc_array += _multi_fuel_constraints(case, thermal_gen, first_uid=len(uc_array) + 1)
    uc_array += _alert_volume_constraints(case, first_uid=len(uc_array) + 1)
    uc_array += _risk_curve_constraints(case, first_uid=len(uc_array) + 1)
    if uc_array:
        system["user_constraint_array"] = uc_array
    if profile_array:
        system["generator_profile_array"] = profile_array
    if battery_array:
        system["battery_array"] = battery_array
    system.update({k: v for k, v in water.items() if v})
    cut_csv = (
        _xm_boundary_cut(case, hydro_gen, water_values)
        if water_values is not None
        else None
    )
    if cut_csv is not None:
        system["future_cost_array"] = [
            {
                "uid": 1,
                "name": "fcf",
                "cuts_file": BOUNDARY_CUTS_FILE,
                "mode": "combined",
            }
        ]

    model_options: dict[str, Any] = {
        "use_single_bus": not line_array,
        "use_kirchhoff": bool(line_array),
        "demand_fail_cost": deficit,
        "scale_objective": 1000.0,
    }
    # Reservoir-gate spill O&M tie-break [USD/hm3] (--spill-om-cost), on top
    # of the --spill-cost psr spillway / waterway prices.
    apply_spill_om_cost(model_options, spill_om_cost)
    if tiers is not None and deficit_segments == "all":
        # Native stepwise curve (study-wide): every demand inherits it
        # (no per-demand fcost); ``demand_fail_cost`` stays the cheapest
        # segment for the soft-pmin / elastic / summary consumers.
        model_options["demand_fail_segments"] = fail_segments(
            [f for f, _ in tiers], [c for _, c in tiers]
        )
    if ctl.use_losses and line_array:
        model_options["line_losses_mode"] = "piecewise"
        model_options["loss_segments"] = 3
    elif any("resistance" in ln for ln in line_array):
        # ``PERDAS TRANSMISION = 0``: the lines keep their R, the losses
        # stay off as in the PSR study (gtopt's default would turn them on).
        model_options["use_line_losses"] = False
    options: dict[str, Any] = {
        "method": method if ns > 1 else "monolithic",
        "input_directory": ".",
        "input_format": "parquet",
        "output_directory": "results",
        "output_format": "parquet",
        "model_options": model_options,
    }
    planning: dict[str, Any] = {
        "options": options,
        "simulation": simulation,
        "system": system,
    }
    if cut_csv is not None:
        planning["_boundary_cuts"] = cut_csv
    # Scene exchangeability (cut sharing one_phi / exchangeable), #1006.
    apply_exchange_groups(planning, logger=logger)
    return planning, sink


BOUNDARY_CUTS_FILE = "boundary_cuts.csv"


def _cumulative_pf(
    case: SddpBlockCase, hydro_gen: dict[int, str], code: int, stage: int
) -> float:
    """Production factor [MW/(m³/s)] of ``code`` plus every plant downstream.

    Follows the turbined water (``TAA``, bypassing out-of-service plants) as
    the water network does; a plant counts only when it is emitted with a
    turbine (a generator and a positive production factor).
    """
    by_code = {h.code: h for h in case.hydros}
    active = set(by_code)
    total = 0.0
    seen: set[int] = set()
    cur: int | None = code
    while cur is not None and cur in by_code and cur not in seen:
        seen.add(cur)
        h = by_code[cur]
        if cur in hydro_gen and h.fp and max(h.fp) > 0:
            total += h.fp[min(stage, len(h.fp) - 1)]
        cur = _resolve_downstream(h.downstream, case.hydro_bypass, active)
    return total


def _xm_boundary_cut(
    case: SddpBlockCase, hydro_gen: dict[int, str], wv: XmWaterValues
) -> str | None:
    """Single boundary cut ``α ≥ Σ wvᵣ·(V̂ᵣ − Vᵣ)`` from XM water values.

    ``wvᵣ`` [$/hm³] = XM value [USD/MWh] × cumulative production factor of
    the reservoir at the last stage [MW/(m³/s)] × 10⁶/3600 [MWh/hm³ per
    MW/(m³/s)] (or XM value [kUSD/hm³] × 1000 with ``units = kusd_hm3``).
    ``V̂ᵣ`` is XM's mean end volume of the month (``Evo Embalses``, fraction
    of the useful volume, mapped onto this case's ``vmin``/``emax``), else
    ``eini``.  Reservoirs XM does not list are left out of the cut (their
    end volume has no value) and reported.
    """
    last = len(case.stages) - 1
    cuts: list[tuple[str, float, float]] = []
    missing: list[str] = []
    for h in case.hydros:
        if not h.has_storage:
            continue
        value = wv.lookup(wv.values, h.name)
        if value is None:
            missing.append(h.name)
            continue
        if wv.units == "kusd_hm3":
            per_hm3 = value * 1000.0
            cum = 0.0
        else:
            cum = _cumulative_pf(case, hydro_gen, h.code, last)
            per_hm3 = value * cum * MWH_PER_HM3_PER_PF
        vmax = h.emax[last] if len(h.emax) > last else h.vmax
        vmax = min(vmax, h.vmax) if vmax > 0 else h.vmax
        frac = wv.lookup(wv.end_fraction, h.name)
        target = h.vmin + frac * (vmax - h.vmin) if frac is not None else h.eini
        cuts.append((f"r_{_ref(h.name)}", per_hm3, target))
        logger.info(
            "boundary cut %-14s wv %8.3f %s x cum_pf %7.4f MW/(m3/s) = "
            "%10.1f USD/hm3, V^ %9.2f hm3 (%s)",
            h.name,
            value,
            "USD/MWh" if wv.units == "usd_mwh" else "kUSD/hm3",
            cum,
            per_hm3,
            target,
            f"{100 * frac:.1f} % useful" if frac is not None else "eini",
        )
    if missing:
        logger.warning(
            "XM water values: %d reservoir(s) not in %s, left out of the "
            "boundary cut: %s",
            len(missing),
            wv.source,
            ", ".join(missing),
        )
    if not cuts:
        logger.warning("XM water values: no reservoir matched; no boundary cut")
        return None
    case.skipped.append(
        f"boundary cut: XM water values {wv.source} {wv.year}-{wv.month:02d} "
        f"({wv.units}) on {len(cuts)} reservoir end volume(s), linearised at "
        "XM's mean end volume of the month"
    )
    return _build_boundary_cut_csv(cuts)


_NO_SUM_LIMIT = 9999.0


def _fmt(v: float) -> str:
    return f"{v:.10g}"


def _sum_limit_constraints(case: SddpBlockCase) -> list[dict[str, Any]]:
    """``csumcirc`` transmission cuts → range user constraints.

    One constraint per run of consecutive stages with the same bounds and
    the same in-service terms: ``LB <= sum(coef * line(...).flow) <= UB,
    for(stage in a..b)``; a side at the PSR "no limit" value (``|v| >=
    9999``) is left open.
    """
    if not case.sum_limits or not case.lines:
        return []
    by_code = {ln.code: ln for ln in case.lines}
    out: list[dict[str, Any]] = []
    for lim in case.sum_limits:
        runs: list[tuple[int, int, tuple[Any, ...]]] = []
        for s in range(len(case.stages)):
            terms = tuple((c, code) for c, code in lim.terms if by_code[code].active[s])
            key = (lim.lb[s], lim.ub[s], terms)
            if runs and runs[-1][2] == key and runs[-1][1] == s - 1:
                runs[-1] = (runs[-1][0], s, key)
            else:
                runs.append((s, s, key))
        for first, last, (lo, hi, terms) in runs:
            has_lo = lo > -_NO_SUM_LIMIT
            has_hi = hi < _NO_SUM_LIMIT
            if not terms or not (has_lo or has_hi):
                continue
            expr = " + ".join(
                f"{_fmt(c)} * line('{by_code[code].name}_{code}').flow"
                for c, code in terms
            ).replace("+ -", "- ")
            if has_lo and has_hi:
                body = f"{_fmt(lo)} <= {expr} <= {_fmt(hi)}"
            elif has_hi:
                body = f"{expr} <= {_fmt(hi)}"
            else:
                body = f"{expr} >= {_fmt(lo)}"
            out.append(
                {
                    "uid": len(out) + 1,
                    "name": f"csum_{lim.code}_{_ref(lim.name)}_{first + 1}",
                    "expression": f"{body}, for(stage in {first + 1}..{last + 1})",
                }
            )
    return out


def _multi_fuel_constraints(
    case: SddpBlockCase, thermal_gen: dict[int, str], first_uid: int
) -> list[dict[str, Any]]:
    """One joint capacity limit per multi-fuel plant (principal + siblings).

    PSR represents a bi/tri-fuel plant as two/three plants on the same
    units (User Manual §7.1.3), so in every block the fuels share them:
    ``Σ_k g_k / pmax_k <= 1``.  Written scaled by the largest ``pmax``
    ``P`` of the stage (MW on both sides): ``Σ_k (P / pmax_k) g_k <= P``,
    one ``user_constraint`` ``fuel_<principal>_<stage>`` per run of stages
    with the same coefficients; a fuel with ``pmax 0`` in a stage is
    already off and leaves the row (a single remaining fuel needs none).
    """
    groups: dict[int, list[Any]] = {}
    by_code = {t.code: t for t in case.thermals}
    for t in case.thermals:
        if t.principal is not None and t.principal in by_code:
            groups.setdefault(t.principal, [by_code[t.principal]]).append(t)
    out: list[dict[str, Any]] = []
    for prin, members in groups.items():
        per_stage: list[tuple[tuple[float, str], ...]] = []
        for s in range(len(case.stages)):
            caps = [(max(m.pmax[s]), thermal_gen[m.code]) for m in members]
            caps = [(p, nm) for p, nm in caps if p > 0]
            per_stage.append(tuple(caps) if len(caps) > 1 else ())
        for first, last, caps in _stage_runs(per_stage):
            if not caps:
                continue
            ref = max(p for p, _ in caps)
            expr = " + ".join(
                (f"{_fmt(ref / p)} * " if abs(ref / p - 1.0) > 1e-12 else "")
                + f"generator('{nm}').generation"
                for p, nm in caps
            )
            out.append(
                {
                    "uid": first_uid + len(out),
                    "name": f"fuel_{thermal_gen[prin]}_{first + 1}",
                    "expression": (
                        f"{expr} <= {_fmt(ref)}, for(stage in {first + 1}..{last + 1})"
                    ),
                    "description": (
                        "multi-fuel plant: the fuels share the units, "
                        "sum(g_k / pmax_k) <= 1"
                    ),
                }
            )
    return out


def _stage_runs(values: list[Any]) -> list[tuple[int, int, Any]]:
    """``(first, last, value)`` runs of equal consecutive values."""
    runs: list[tuple[int, int, Any]] = []
    for s, v in enumerate(values):
        if runs and runs[-1][2] == v:
            runs[-1] = (runs[-1][0], s, v)
        else:
            runs.append((s, s, v))
    return runs


def _seepage_fields(points: list[tuple[float, float]]) -> dict[str, Any]:
    """``ReservoirSeepage`` coefficients of a PSR filtration × volume curve.

    A constant curve is ``slope 0, constant F``; otherwise one segment per
    pair of consecutive points (``slope`` m³/s per hm³, ``constant`` = the
    y-intercept at V = 0, the gtopt / PLP convention), the active segment
    picked from the stage-initial volume.
    """
    flows = [f for _, f in points]
    if len(points) == 1 or max(flows) - min(flows) < 1e-12:
        return {"slope": 0.0, "constant": flows[0]}
    segs = []
    for (v0, f0), (v1, f1) in pairwise(points):
        slope = (f1 - f0) / (v1 - v0)
        segs.append({"volume": v0, "slope": slope, "constant": f0 - slope * v0})
    return {
        "slope": segs[0]["slope"],
        "constant": segs[0]["constant"],
        "segments": segs,
    }


def _hydro_gcost(
    sink: _TableSink, guid: int, om_cost: list[float], nb: int
) -> float | str:
    """Hydro ``gcost`` [$/MWh]: the PSR variable O&M cost (``Cos.O&M``)."""
    if not om_cost:
        return 0.0
    const = _const_list(om_cost)
    if const is not None:
        return const
    return sink.add_tb("Generator", "gcost", guid, _t_as_tb(om_cost, nb))


def _alert_volume_constraints(
    case: SddpBlockCase, first_uid: int = 1
) -> list[dict[str, Any]]:
    """``vale`` alert volumes → soft floors on the end-of-stage volume.

    The reservoir already carries the minimum operative volume as its
    ``soft_emin``; the alert curve is a second, cheaper floor above it, so
    it is a stage-scope user constraint ``reservoir('r_X').efin >= v`` per
    run of stages with the same value, with ``penalty`` = the alert cost
    [$/hm³] on the hm³ shortfall (stages at 0 have no row).
    """
    out: list[dict[str, Any]] = []
    for h in case.hydros:
        if not h.alert_emin or h.alert_cost <= 0 or not h.has_storage:
            continue
        for first, last, v in _stage_runs(h.alert_emin):
            if v <= 0:
                continue
            out.append(
                {
                    "uid": first_uid + len(out),
                    "name": f"vale_{_ref(h.name)}_{first + 1}",
                    "expression": (
                        f"reservoir('r_{_ref(h.name)}').efin >= {_fmt(v)}, "
                        f"for(stage in {first + 1}..{last + 1})"
                    ),
                    "scope": "stage",
                    "constraint_type": "raw",
                    "penalty": h.alert_cost,
                    "description": "PSR alert volume (vale) [hm3], penalty USD/hm3",
                }
            )
    return out


def _risk_curve_constraints(
    case: SddpBlockCase, first_uid: int = 1
) -> list[dict[str, Any]]:
    """PSR risk-aversion curve (CAR) → one soft energy floor per stage.

    PSR Methodology eq. 4.18, on the end-of-stage volumes ``v_j``::

        Σ_j ρ_j (v_j − vmin_j) + δ ≥ car_t · Σ_j ρ_j (vmax_jt − vmin_j)

    with ``ρ_j`` the accumulated production factor of reservoir ``j``
    (own + every plant downstream) in MWh/hm³ and ``vmax_jt`` the stage
    ceiling ``emax``.  Written with the constant terms on the right:
    ``Σ ρ_j·efin_j ≥ Σ ρ_j·vmin_j + car_t · Σ ρ_j (vmax_jt − vmin_j)``
    [MWh]; the slack ``δ`` [MWh] costs ``penalty`` [$/MWh].
    """
    curve = case.risk_curve
    if curve is None:
        return []
    acc = accumulated_production_factor(case.hydros, bypass=case.hydro_bypass)
    res = [
        (h, acc.get(h.code, 0.0) / HM3_PER_M3S_H)
        for h in case.hydros
        if h.has_storage and acc.get(h.code, 0.0) > 0
    ]
    if not res:
        return []
    lhs = " + ".join(
        f"{_fmt(rho)} * reservoir('r_{_ref(h.name)}').efin" for h, rho in res
    )
    floor = sum(rho * h.vmin for h, rho in res)
    rhs: list[float] = []
    for t, car in enumerate(curve.car):
        if car <= 0:
            rhs.append(0.0)
            continue
        storable = sum(
            rho * ((h.emax[t] if t < len(h.emax) else h.vmax) - h.vmin)
            for h, rho in res
        )
        rhs.append(floor + car * storable)
    out: list[dict[str, Any]] = []
    for first, last, v in _stage_runs(rhs):
        if v <= 0:
            continue
        out.append(
            {
                "uid": first_uid + len(out),
                "name": f"car_{_ref(curve.name)}_{first + 1}",
                "expression": (
                    f"{lhs} >= {_fmt(v)}, for(stage in {first + 1}..{last + 1})"
                ),
                "scope": "stage",
                "constraint_type": "raw",
                "penalty": curve.penalty,
                "description": (
                    f"PSR risk-aversion curve (CAR) {100 * curve.car[first]:.4g} "
                    "% of the maximum storable energy [MWh], penalty USD/MWh"
                ),
            }
        )
    return out


def _bit_reversed_order(n: int) -> list[int]:
    """0..n-1 in van der Corput order: every prefix spreads over the range."""
    bits = max(1, (n - 1).bit_length())
    keys = sorted(range(1 << bits), key=lambda i: int(f"{i:0{bits}b}"[::-1], 2))
    return [i for i in keys if i < n]


def _stratified_apertures(case: SddpBlockCase, stage: int) -> list[int]:
    """Aperture uids of one phase ordered so any prefix is stratified.

    Scenarios are ranked by their total natural inflow in ``stage`` and
    visited in bit-reversed rank order (median first, then the quartiles,
    …), so ``sddp_options.num_apertures = N`` keeps N hydrologies spread
    across the dry-to-wet range instead of the first N series.
    """
    n = len(case.scenarios)
    totals = [
        sum(series[i][stage] for series in case.inflows.values()) for i in range(n)
    ]
    ranked = sorted(range(n), key=lambda i: (totals[i], i))
    return [ranked[r] + 1 for r in _bit_reversed_order(n)]


def _phase_wetness(
    case: SddpBlockCase, hydro_gen: dict[int, str], stage: int
) -> dict[int, float]:
    """Wetness of every aperture (scenario) in ``stage``: aperture uid → value.

    Inflow energy [MWh] = Σ over plants of the natural inflow of the plant's
    stations [m³/s] × the production factor of the plant and of every
    turbine downstream in that stage [MW/(m³/s)] (:func:`_cumulative_pf`)
    × the stage hours [h].  Stations follow the water network: a station
    belongs to the first plant that lists it, plus the ``extra_stations``
    rerouted from out-of-service plants.  When no inflow reaches a
    turbine (no production factors), the inflow volume Σ inflow × hours
    [m³/s·h] is used instead.
    """
    n = len(case.scenarios)
    hours = sum(case.stages[stage].durations) if stage < len(case.stages) else 0.0

    def flow(st: int, i: int) -> float:
        rows = case.inflows.get(st, [])
        row = rows[i] if i < len(rows) else []
        return row[stage] if stage < len(row) else 0.0

    owner: dict[int, int] = {}
    for h in case.hydros:
        if h.station and h.station in case.inflows:
            owner.setdefault(h.station, h.code)
    energy = [0.0] * n
    for h in case.hydros:
        stations = [
            st
            for st in [
                *([h.station] if h.station and owner.get(h.station) == h.code else []),
                *h.extra_stations,
            ]
            if st in case.inflows
        ]
        if not stations:
            continue
        pf = _cumulative_pf(case, hydro_gen, h.code, stage)
        if pf <= 0:
            continue
        for i in range(n):
            energy[i] += sum(flow(st, i) for st in stations) * pf * hours
    if not any(energy):
        energy = [sum(flow(st, i) for st in case.inflows) * hours for i in range(n)]
    return {i + 1: e for i, e in enumerate(energy)}


def _phase_apertures(
    case: SddpBlockCase, hydro_gen: dict[int, str], stage: int, order: str
) -> list[int] | None:
    """``Phase.apertures`` of the one-stage phase ``stage`` (``None`` = omit)."""
    n = len(case.scenarios)
    if order == "wettest" and n > 1:
        # The sort is NOT cosmetic: gtopt's wet transfer of a failed
        # aperture's mass (next_wetter_feasible_aperture_target) ranks
        # wetness by position in this list, so any other ``order`` makes
        # the 1.4 infeasibility transfer pick a wrong target.
        return order_wettest_first(
            range(1, n + 1), _phase_wetness(case, hydro_gen, stage)
        )
    if order == "stratified" and n > 2:
        return _stratified_apertures(case, stage)
    return None


SPILL_DESTINATIONS = ("sink", "downstream")
SPILL_COSTS = ("none", "psr")


def _flood_months(
    case: SddpBlockCase, h: Any, series: list[list[float]], cap: float
) -> list[str]:
    """Months whose own inflow exceeds turbine + spillway capacity.

    Only the plant's own (incremental) inflow; upstream releases would add
    to it.  One line per hydrology with its worst month.
    """
    out: list[str] = []
    for i, row in enumerate(series):
        excess: list[tuple[float, int]] = []
        for t, q_in in enumerate(row):
            qt = h.qmax[t] if t < len(h.qmax) else 0.0
            if qt <= 0 < h.pot[t]:
                continue  # turbine without a flow limit
            room = cap + (qt if h.pot[t] > 0 else 0.0)
            if q_in > room:
                excess.append((q_in - room, t))
        if excess:
            over, t = max(excess)
            st = case.stages[t]
            year = case.hydro_years[i] if i < len(case.hydro_years) else i + 1
            out.append(
                f"{h.name}: hydrology {year}, {st.year}-{st.month:02d}: inflow "
                f"{row[t]:.0f} m3/s > turbine + spillway {row[t] - over:.0f} m3/s"
            )
    return out


def _build_water_network(
    case: SddpBlockCase,
    sink: _TableSink,
    hydro_gen: dict[int, str],
    *,
    spillway: bool = True,
    spill_destination: str = "sink",
    spill_cost: str = "none",
    pond_hm3: float = DEFAULT_POND_HM3,
    spillway_capacity: str = "source",
    spillway_default: float = DEFAULT_SPILLWAY_CAPACITY,
    spillway_capacities: dict[str, float] | None = None,
) -> dict[str, list[dict[str, Any]]]:
    """Junctions, reservoirs, turbines, waterways and inflows of the cascade.

    PSR's spill ``s`` (to ``VAA``) is part of the plant's total outflow
    (Methodology Manual eq. 4.5: min/max total outflow bound ``u + s``),
    so with ``mntome`` / ``mxtome`` it leaves through the capped outlet.

    Reservoirs (usable storage ``VMax - VMin`` >= ``pond_hm3``) vs ponds: a
    plant with less usable storage (or none) is a run-of-river intake whose spill is the
    river bypassing it, kept as PSR routes it (``s_`` to ``VAA``) for
    river continuity.  ``spillway`` (default) changes reservoirs only:

    * ``spill_destination="sink"`` (default): reservoir spill never enters
      the basin.  PSR's spill target is dropped, so the spill is the
      reservoir's own junction drain (the outlet's, with mntome/mxtome),
      and with an outlet a spillway ``vt_<plant>`` from the reservoir
      junction to the sink, outside the outlet, so the total-outflow caps
      bind only the controlled release.  Spilled water can never be
      turbined, withdrawn or counted towards a minimum flow downstream
      (no incentive to route a release around a cap).
    * ``"downstream"``: PSR routing (``s_`` to ``VAA``), plus with an
      outlet a ``vt_<plant>`` to the ``VAA`` plant (else the sink).

    Spillway capacity (``fmax`` of ``vt_``; PSR has no such field):
    ``spillway_capacity="source"`` (default) — the published capacity of
    the dam (``spillway_capacities``, default ``data/*_spillway_capacity.csv``)
    else ``spillway_default``; ``"default"`` — ``spillway_default`` for
    all; ``"none"`` — uncapped.  A reservoir without an outlet whose
    monthly inflow exceeds turbine plus spillway capacity is reported
    (flood infeasible when full).  The PSR river spill ``s_`` of ponds and
    run-of-river plants stays uncapped.
    ``spill_cost``: ``"none"`` (default) — no spill is priced (spillway,
    PSR spill ``s_`` and junction drains); ``"psr"`` — every spill path
    at the ``sddp.dat`` spill penalty (``vert``), for comparison.
    """
    if spillway_capacity not in SPILLWAY_CAPACITIES:
        raise ValueError(
            f"spillway_capacity must be one of {SPILLWAY_CAPACITIES}, "
            f"got {spillway_capacity!r}"
        )
    if spillway_capacity == "source" and spillway_capacities is None:
        spillway_capacities = load_spillway_capacities()
    published = (spillway_capacities or {}) if spillway_capacity == "source" else {}
    if spill_cost not in SPILL_COSTS:
        raise ValueError(f"spill_cost must be one of {SPILL_COSTS}, got {spill_cost!r}")
    if spill_destination not in SPILL_DESTINATIONS:
        raise ValueError(
            f"spill_destination must be one of {SPILL_DESTINATIONS}, "
            f"got {spill_destination!r}"
        )
    nb = case.num_blocks
    by_code = {h.code: h for h in case.hydros}
    active = set(by_code)
    spill_price = (
        case.control.spill_penalty * 1000.0 * HM3_PER_M3S_H
        if spill_cost == "psr"
        else 0.0
    )
    jn: dict[int, str] = {h.code: f"j_{_ref(h.name)}" for h in case.hydros}
    junctions: list[dict[str, Any]] = []
    reservoirs: list[dict[str, Any]] = []
    turbines: list[dict[str, Any]] = []
    waterways: list[dict[str, Any]] = []
    flows: list[dict[str, Any]] = []
    seepages: list[dict[str, Any]] = []
    spillways: list[str] = []
    to_sink: list[str] = []  # reservoirs whose PSR spill target was dropped
    branch: list[str] = []  # diversion reservoirs that keep the PSR spill

    def _reaches(start: int | None, target: int) -> bool:
        """``target`` is on the river below ``start`` (turbined or spilled)."""
        seen: set[int] = set()
        todo = [start] if start is not None else []
        while todo:
            c = todo.pop()
            if c == target:
                return True
            if c in seen:
                continue
            seen.add(c)
            hc = by_code[c]
            for nxt in (hc.downstream, hc.spill_to):
                d = _resolve_downstream(nxt, case.hydro_bypass, active)
                if d is not None and d != c:
                    todo.append(d)
        return False

    defaulted: list[str] = []  # spillways at the default capacity
    floods: list[str] = []  # inflow > turbine + spillway capacity
    station_owner: dict[int, int] = {}
    for h in case.hydros:
        if h.station and h.station in case.inflows:
            station_owner.setdefault(h.station, h.code)

    def new_junction(nm: str, drain: bool) -> None:
        item: dict[str, Any] = {"uid": len(junctions) + 1, "name": nm}
        if drain:
            item["drain"] = True
            if spill_price > 0:
                item["drain_cost"] = spill_price
        junctions.append(item)

    def new_waterway(**fields: Any) -> int:
        uid = len(waterways) + 1
        waterways.append(build_json_item(uid=uid, **fields))
        return uid

    for h in case.hydros:
        j = jn[h.code]
        down = _resolve_downstream(h.downstream, case.hydro_bypass, active)
        spill = _resolve_downstream(h.spill_to, case.hydro_bypass, active)
        if spill == h.code:
            spill = None
        if down == h.code:
            down = None
        has_min = any(v > 0 for v in h.min_outflow)
        has_max = h.max_outflow_cost > 0 and any(v > 0 for v in h.max_outflow)
        use_outlet = has_min or has_max
        own = (
            [h.station] if h.station and station_owner.get(h.station) == h.code else []
        )
        stations = [st for st in [*own, *h.extra_stations] if st in case.inflows]
        series = (
            [
                [sum(vals) for vals in zip(*rows)]
                for rows in zip(*(case.inflows[st] for st in stations))
            ]
            if stations
            else []
        )  # [scenario][stage] m3/s
        is_reservoir = spillway and h.vmax - h.vmin >= pond_hm3
        vt_to: str | None = None  # spillway target (None = the sink)
        if (
            is_reservoir
            and spill_destination == "sink"
            and spill is not None
            and not _reaches(down, spill)
        ):
            # A diversion: the turbined water leaves for another river and
            # the VAA plant gets this river only through the spill (PSR's
            # Jordao -> Jordao Fic01).  Sending it to the sink would cut
            # that plant off and make its minimum outflow infeasible.
            branch.append(f"{h.name} (VAA {by_code[spill].name})")
        elif is_reservoir and spill_destination == "sink":
            if spill is not None:
                to_sink.append(f"{h.name} (VAA {by_code[spill].name})")
            spill = None
        elif is_reservoir and spill is not None:
            vt_to = jn[spill]
        src = f"jo_{_ref(h.name)}" if use_outlet else j
        # a reservoir spills through its (capped) spillway vt_, not a drain
        new_junction(j, drain=(spill is None and not use_outlet and not is_reservoir))
        if use_outlet:
            # Every release (turbined + spilled) leaves ``j`` through the
            # outlet ``j → jo``: ``out_`` carries the mntome floor and the
            # mxtome cap; with a cap, the priced parallel ``xs_`` takes any
            # flow above it (PSR soft maximum total outflow).
            new_junction(src, drain=spill is None)
            wuid = len(waterways) + 1
            new_waterway(
                name=f"out_{_ref(h.name)}",
                junction_a=j,
                junction_b=src,
                fmin=(
                    sink.add_tb("Waterway", "fmin", wuid, _t_as_tb(h.min_outflow, nb))
                    if has_min
                    else None
                ),
                fmin_fcost=(h.min_outflow_cost or None) if has_min else None,
                fmax=(
                    sink.add_tb(
                        "Waterway",
                        "fmax",
                        wuid,
                        _t_as_tb(
                            [v if v > 0 else _UNLIMITED_FLOW for v in h.max_outflow],
                            nb,
                        ),
                    )
                    if has_max
                    else None
                ),
            )
            if has_max:
                new_waterway(
                    name=f"xs_{_ref(h.name)}",
                    junction_a=j,
                    junction_b=src,
                    fcost=h.max_outflow_cost,
                )

        if h.has_storage:
            ruid = len(reservoirs) + 1
            emax_grid = _t_as_tb(h.emax, nb)
            res: dict[str, Any] = {
                "uid": ruid,
                "name": f"r_{_ref(h.name)}",
                "junction": j,
                "capacity": h.vmax,
                "emin": h.vmin,
                "emax": _tb_field(sink, "Reservoir", "emax", ruid, emax_grid),
                "eini": h.eini,
                "flow_conversion_rate": _FLOW_CONVERSION_RATE,
                "use_state_variable": True,
                # Bound the net extraction column (free otherwise).
                "fmin": -_UNLIMITED_FLOW,
                "fmax": _UNLIMITED_FLOW,
            }
            if any(v > h.vmin for v in h.soft_emin) and h.soft_emin_cost > 0:
                res["soft_emin"] = _tb_field(
                    sink,
                    "Reservoir",
                    "soft_emin",
                    ruid,
                    _t_as_tb(
                        [
                            min(v, h.emax[t] if t < len(h.emax) else h.vmax)
                            for t, v in enumerate(h.soft_emin)
                        ],
                        nb,
                    ),
                )
                res["soft_emin_cost"] = h.soft_emin_cost
            reservoirs.append(res)
            if h.seepage:
                to = _resolve_downstream(h.seepage_to, case.hydro_bypass, active)
                wname = f"filt_{_ref(h.name)}"
                new_waterway(
                    name=wname,
                    junction_a=j,
                    junction_b=jn[to] if to is not None and to != h.code else None,
                )
                seepages.append(
                    {
                        "uid": len(seepages) + 1,
                        "name": wname,
                        "waterway": wname,
                        "reservoir": res["name"],
                        **_seepage_fields(h.seepage),
                    }
                )
            if is_reservoir and (use_outlet or spill is None):
                spillways.append(h.name)
                cap: float | None = None
                if spillway_capacity != "none":
                    cap = published.get(h.name)
                    if cap is None:
                        cap = spillway_default
                        defaulted.append(h.name)
                new_waterway(
                    name=f"vt_{_ref(h.name)}",
                    junction_a=j,
                    junction_b=vt_to,
                    fmax=cap,
                    fcost=spill_price or None,
                )
                if cap is not None and not use_outlet:
                    floods.extend(_flood_months(case, h, series, cap))

        gen = hydro_gen.get(h.code)
        fp = h.fp
        qcap = [q if q > 0 else 0.0 for q in h.qmax]
        has_turbine = gen is not None and max(fp) > 0
        qmin_grid = _min_turbine_grid(h, nb, has_turbine)
        if has_turbine:
            # QMin = minimum TURBINED flow (the total outflow minimum is
            # min_outflow above): the turbine takes its water from its own
            # junction, fed only by a waterway that carries the floor.
            t_src = src
            if qmin_grid is not None:
                t_src = f"jt_{_ref(h.name)}"
                new_junction(t_src, drain=False)
                wuid = len(waterways) + 1
                new_waterway(
                    name=f"qmin_{_ref(h.name)}",
                    junction_a=src,
                    junction_b=t_src,
                    fmin=sink.add_tb("Waterway", "fmin", wuid, qmin_grid),
                    fmin_fcost=h.min_turbine_cost or None,
                )
            tuid = len(turbines) + 1
            pf_c = _const_list(fp)
            q_c = _const_list(qcap)
            turbines.append(
                build_json_item(
                    uid=tuid,
                    name=f"tb_{_ref(h.name)}",
                    junction_a=t_src,
                    junction_b=jn[down] if down else None,
                    generator=gen,
                    production_factor=(
                        pf_c
                        if pf_c is not None
                        else sink.add_t("Turbine", "production_factor", tuid, fp)
                    ),
                    capacity=(
                        (q_c if q_c > 0 else None)
                        if q_c is not None
                        else sink.add_t(
                            "Turbine",
                            "capacity",
                            tuid,
                            [q if q > 0 else _UNLIMITED_FLOW for q in qcap],
                        )
                    ),
                )
            )
        elif down is not None:
            wuid = len(waterways) + 1
            q_c = _const_list(qcap)
            new_waterway(
                name=f"q_{_ref(h.name)}",
                junction_a=src,
                junction_b=jn[down],
                fmin=(
                    sink.add_tb("Waterway", "fmin", wuid, qmin_grid)
                    if qmin_grid is not None
                    else None
                ),
                fmin_fcost=(h.min_turbine_cost or None) if qmin_grid else None,
                fmax=(
                    (q_c if q_c > 0 else None)
                    if q_c is not None
                    else sink.add_tb(
                        "Waterway",
                        "fmax",
                        wuid,
                        _t_as_tb([q if q > 0 else _UNLIMITED_FLOW for q in qcap], nb),
                    )
                ),
            )

        elif qmin_grid is not None:
            # No plant and no turbined-water destination: the floor leaves
            # the system as an exact release (no free path past the spill).
            wuid = len(waterways) + 1
            new_waterway(
                name=f"qmin_{_ref(h.name)}",
                junction_a=src,
                fmin=sink.add_tb("Waterway", "fmin", wuid, qmin_grid),
                fmax=sink.add_tb("Waterway", "fmax", wuid, qmin_grid),
                fmin_fcost=h.min_turbine_cost or None,
            )

        if spill is not None:
            new_waterway(
                name=f"s_{_ref(h.name)}",
                junction_a=src,
                junction_b=jn[spill],
                fcost=spill_price or None,
            )

        if any(v > 0 for v in h.irrigation):
            wuid = len(waterways) + 1
            grid = _t_as_tb(h.irrigation, nb)
            new_waterway(
                name=f"irr_{_ref(h.name)}",
                junction_a=j,
                fmin=sink.add_tb("Waterway", "fmin", wuid, grid),
                fmax=sink.add_tb("Waterway", "fmax", wuid, grid),
                fmin_fcost=h.irrigation_cost or None,
            )

        if series:
            cube = [_t_as_tb(row, nb) for row in series]  # [scn][stage][block]
            if any(v > 0 for g in cube for r in g for v in r):
                fuid = len(flows) + 1
                flows.append(
                    {
                        "uid": fuid,
                        "name": f"in_{_ref(h.name)}",
                        "junction": j,
                        "direction": 1,
                        "discharge": sink.add_stb(
                            "Flow", "discharge", fuid, cube, case.scenarios
                        ),
                    }
                )
    logger.info(
        "water network: %d junctions, %d reservoirs, %d turbines, %d waterways, "
        "%d inflows",
        len(junctions),
        len(reservoirs),
        len(turbines),
        len(waterways),
        len(flows),
    )
    if branch:
        logger.info(
            "reservoir spill kept on its PSR river (VAA not reachable through "
            "the turbined water, a diversion): %d reservoir(s): %s",
            len(branch),
            ", ".join(branch),
        )
    if to_sink:
        logger.info(
            "reservoir spill to the sink (never enters the basin; "
            "--spill-destination downstream keeps the PSR VAA): %d reservoir(s): "
            "%s",
            len(to_sink),
            ", ".join(to_sink),
        )
    if defaulted:
        logger.warning(
            "spillway capacity: no published value for %d reservoir(s), "
            "default %g m3/s (flag: check the dam): %s",
            len(defaulted),
            spillway_default,
            ", ".join(defaulted),
        )
    for msg in floods:
        logger.warning("flood infeasible when full: %s", msg)
    if spillways:
        logger.info(
            "spillways: %d reservoir(s) get an overflow vt_* to %s "
            "(outside any total-outflow outlet): %s",
            len(spillways),
            "the sink" if spill_destination == "sink" else "the VAA plant",
            ", ".join(spillways),
        )
    return {
        "junction_array": junctions,
        "waterway_array": waterways,
        "reservoir_array": reservoirs,
        "turbine_array": turbines,
        "flow_array": flows,
        "reservoir_seepage_array": seepages,
    }


def write_sddp_case(  # pylint: disable=too-many-arguments
    case: SddpBlockCase,
    output_dir: Path,
    output_file: Path,
    *,
    name: str,
    method: str = "sddp",
    compression: str = "zstd",
    deficit_segments: str = "first",
    coupler_mode: str = DEFAULT_COUPLER_MODE,
    spillway: bool = True,
    spill_destination: str = "sink",
    spill_cost: str = "none",
    pond_hm3: float = DEFAULT_POND_HM3,
    spillway_capacity: str = "source",
    spillway_default: float = DEFAULT_SPILLWAY_CAPACITY,
    water_values: XmWaterValues | None = None,
    spill_om_cost: float | None = None,
    aperture_order: str = DEFAULT_APERTURE_ORDER,
) -> Path:
    """Write the planning JSON + Parquet tables; returns the JSON path."""
    planning, sink = build_sddp_planning(
        case,
        name=name,
        method=method,
        deficit_segments=deficit_segments,
        coupler_mode=coupler_mode,
        spillway=spillway,
        spill_destination=spill_destination,
        spill_cost=spill_cost,
        pond_hm3=pond_hm3,
        spillway_capacity=spillway_capacity,
        spillway_default=spillway_default,
        water_values=water_values,
        spill_om_cost=spill_om_cost,
        aperture_order=aperture_order,
    )
    output_dir.mkdir(parents=True, exist_ok=True)
    files = sink.write(output_dir, compression=compression)
    cut_csv = planning.pop("_boundary_cuts", None)
    if cut_csv is not None:
        # Relative ``cuts_file``: gtopt resolves it against
        # ``options.input_directory`` (``.``), so the case stays relocatable.
        (output_dir / BOUNDARY_CUTS_FILE).write_text(cut_csv, encoding="utf-8")
        logger.info("wrote boundary cut: %s", output_dir / BOUNDARY_CUTS_FILE)
    write_planning(planning, output_file)
    logger.info("wrote %d parquet tables under %s", len(files), output_dir)
    return output_file
