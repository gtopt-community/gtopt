# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build a gtopt planning from an AMEBA package.

Element mapping (``docs/scripts/ameba2gtopt.md``):

* ``Busbar`` -> Bus; ``System.busbar_ref`` -> ``reference_theta = 0``.
* ``Branch`` -> Line.  Existing branches keep ``x`` (p.u. on ``sbase``,
  ``line_impedance_units = "pu"``) and ``r`` when AMEBA models losses;
  candidates (``candidate`` + ``dimensioned``) are continuous expansion
  lines, transport model by default.
* ``ThermalGenerator`` -> Generator, ``gcost = vomc + heat rate × fuel
  price`` per year, CO2 rate into one ``co2`` EmissionZone priced at
  ``co2_emission_tax``.
* ``HydroGenerator`` -> Generator + Turbine on its ``HydroGroup``
  junction; pump-mode units get a Pump.
* ``PvGenerator`` / ``WindGenerator`` -> Generator + GeneratorProfile
  (zone profile of the ``power`` series).
* ``CSPGenerator`` -> solar-field Generator (internal bus) + thermal
  storage Battery + power-block Generator, coupled by user constraints
  (field = solar multiple × block, storage = hours × block).
* ``ESS`` -> Battery with power and energy expansion axes
  (``energy_power_ratio`` = hours).
* ``Load`` -> Demand, ``lmax = demand × projection factor``, failure cost
  ``voll``.
* ``Dam`` / ``HydroNode`` / ``HydroGroup`` -> Junction (+ Reservoir for
  dams); ``HydroConnection`` -> Flow (inflow), Waterway (waterway,
  released, spilled), Turbine outlet (turbinated), Reservoir overflow
  spill, ReservoirSeepage (filtrated), FlowRight (irrigation), Pump
  (pumped).
* ``ControlArea`` reserve requirements -> ReserveZone + ReserveProvision.
* ``max_pv_penetration`` / ``max_wind_penetration`` -> yearly caps on
  the new PV / wind capacity (user constraints).

Units: MW, MWh, USD, USD/MWh, hm³, m³/s.  AMEBA investment costs are
USD/kW (overnight) and fixed O&M USD/kW-year; gtopt gets
``annual_capcost`` = cost × 1000 × CRF(rate, lifetime) [USD/MW-year] and
``fixed_om_cost`` × 1000 [USD/MW-year].
"""

from __future__ import annotations

import logging
from collections.abc import Callable
from dataclasses import dataclass, field
from typing import Any, Literal

import numpy as np
import pandas as pd

from ameba2gtopt.reader import AmebaPackage, Series, parse_times
from ameba2gtopt.timegrid import TimeGrid, YearWeighting, build_time_grid, crf

logger = logging.getLogger("ameba2gtopt")

#: AMEBA thermal fuel types -> technology label of the AMEBA reports.
FUEL_TECH = {
    "coal": "Coal",
    "gnl": "LNG",
    "lng": "LNG",
    "gas": "Gas",
    "diesel": "Diesel",
    "biomass": "Biomass",
    "fueloil": "Fueloil",
    "geothermal": "Geothermal",
    "cogeneration": "Cogeneration",
    "nuclear": "Nuclear",
}
MONTH_NAMES = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)
#: Values at or above this are "no limit" in AMEBA tables (99999, 1e100).
UNLIMITED = 9.0e4
#: Series parameters that are yearly patterns when given for one year.
CYCLIC_PARAMS = ("power", "inflows_qm3", "irrigations_qm3")
#: Flow fed to the sea node of seawater pumped storage [m³/s].
SEA_SUPPLY = 1.0e4
#: Volume of 1 m³/s held for one hour [hm³].
HM3_PER_FLOW_HOUR = 0.0036
#: ``non_physical_inflow_penalty`` per USD/((m³/s)·h) of the LP.  The
#: published run caps every dam's water value at exactly 800 USD/((m³/s)·h)
#: (``di_volumes`` "value of water" whenever "Dam non physical inflow" is
#: used) with ``non_physical_inflow_penalty = 80000``.
NPI_PENALTY_DIVISOR = 100.0


def npi_cost(penalty: float) -> float:
    """Cost [USD/((m³/s)·h)] of AMEBA's artificial dam inflow."""
    return penalty / NPI_PENALTY_DIVISOR


#: Generator ``type`` tag of PV and wind units (secondary reserve rule).
VRE_TYPE = {"PV": "pv", "Wind": "wind"}

LineLosses = Literal["data", "none"]
CandidateKvl = Literal["transport", "disjunctive"]
Network = Literal["transport", "kvl"]
ThermalCommitment = Literal["none", "relaxed", "mip"]
#: ``none``: one monolithic LP; ``year``: one SDDP phase per modeled year.
Phases = Literal["none", "year"]
#: SDDP training budget and relative gap of ``--phases year``.  The case
#: is deterministic (one hydrology), so LB and UB meet; the state is every
#: built capacity (``capainst``) plus the reservoir volumes.
SDDP_MAX_ITERATIONS = 200
SDDP_CONVERGENCE_TOL = 1e-3
#: ``commitment_period`` [h] longer than any stage: one status per stage.
STAGE_COMMITMENT_PERIOD = 8784.0


@dataclass
class ConvertOptions:  # pylint: disable=too-many-instance-attributes
    """Options of the conversion."""

    name: str = "ameba"
    years: list[int] | None = None
    months: list[int] | None = None
    hours_per_block: int = 1
    #: Row of the scenario-tuple table (default: the first one).
    scenario: str | None = None
    year_weighting: YearWeighting = "fill"
    last_year_span: int = 1
    #: Annual discount rate; default ``System.interest_rate``.
    discount_rate: float | None = None
    #: ``transport`` (default; the published AMEBA run has no KVL) or
    #: ``kvl`` (DC power flow with the branch reactances).
    network: Network = "transport"
    #: ``none`` (default; the published run reports zero losses) or
    #: ``data`` (resistive losses where the branch has ``losses``).
    line_losses: LineLosses = "none"
    candidate_kvl: CandidateKvl = "transport"
    reserves: bool = True
    penetration_limits: bool = True
    #: AMEBA's penalised artificial dam inflow (``non_physical_inflow``).
    non_physical_inflow: bool = False
    #: Multiply each load by its ``LoadProjection`` ``factor`` series.  The
    #: published run does not (its served load is the ``demand`` series
    #: times one uniform factor), hence off by default.
    load_projection: bool = False
    #: Thermal minimum stable output: ``none`` (pure LP, no floor),
    #: ``relaxed`` (LP relaxation of the commitment) or ``mip``.  The
    #: published run keeps every committed unit at or above
    #: ``pmin × (1 - unavailability)(1 - forced_outage_rate)`` (98.9 % of
    #: the on-blocks of ``flex = flexible`` units, 87.7 % of the
    #: ``stage_block_scenario`` ones) and commits the latter for a whole
    #: stage (e.g. CTTOCOPILLA_U16 at 100.5 MW in all 24 hours of January
    #: 2030 at 0.4..33 USD/MWh, cost 46.6 USD/MWh).
    thermal_commitment: ThermalCommitment = "none"
    #: Multiplier of ``Irrigation.voli`` [USD/((m³/s)·h)].  The published
    #: run serves every irrigation it physically can although its dam
    #: water values (300..800 USD/((m³/s)·h)) exceed ``voli = 100``: the
    #: shortfall is priced far above ``voli`` read as USD/((m³/s)·h).
    #: ``--legacy-profile ameba`` sets 100 (10 000 USD/((m³/s)·h), above
    #: the 800 artificial-inflow cap, so irrigation is served first).
    irrigation_cost_scale: float = 1.0
    #: Network-loss allowance ``x``: every load is ``demand / (1 - x)``.
    #: The published run serves ``demand / 0.97`` (``--legacy-profile
    #: ameba`` sets 0.03); 0 = the demand series as given.
    demand_loss_allowance: float = 0.0
    #: AMEBA's built-in secondary reserve rule: requirement
    #: ``rsreq + pv × PV generation + wind × wind generation`` [MW] per
    #: block, up and down (published run: 0.1 and 0.2).  ``None`` = the
    #: fixed ``rsreq_up`` / ``rsreq_down`` only.
    secondary_reserve_vre: tuple[float, float] | None = None
    #: Drop generators whose largest per-stage pmax is below this [MW].
    min_unit_mw: float = 0.0
    scale_objective: float = 1000.0
    #: ``none`` (default): ``method = monolithic``, one LP over every
    #: stage.  ``year``: ``method = sddp`` with one phase per modeled year
    #: (its 12 month-stages solved together); the built capacity and the
    #: reservoir volumes cross the phase boundaries as SDDP state.
    phases: Phases = "none"
    sddp_max_iterations: int = SDDP_MAX_ITERATIONS
    sddp_convergence_tol: float = SDDP_CONVERGENCE_TOL


@dataclass
class ConvertResult:
    """A converted case: the planning JSON plus its input tables."""

    planning: dict[str, Any]
    #: (class, field) -> long table ``stage, block, uid, value``.
    tables: dict[tuple[str, str], pd.DataFrame]
    #: gtopt element -> AMEBA technology (for the comparison reports).
    technology: pd.DataFrame
    warnings: list[str] = field(default_factory=list)


class _Tables:
    """Per-(stage, block) schedules, written as input tables."""

    def __init__(self, grid: TimeGrid) -> None:
        self.grid = grid
        self.rows: dict[tuple[str, str], list[pd.DataFrame]] = {}
        nst = len(grid.stages)
        nbl = grid.blocks_per_stage
        self._stage = np.repeat([s.uid for s in grid.stages], nbl).astype("int32")
        self._block = np.tile(np.arange(1, nbl + 1), nst).astype("int32")
        self._block = self._block + np.repeat(
            [s.first_block for s in grid.stages], nbl
        ).astype("int32")

    def sched(self, cls: str, fld: str, uid: int, values: np.ndarray) -> Any:
        """A scalar when *values* (stages × blocks) is constant, else a file."""
        arr = np.asarray(values, dtype=float).reshape(len(self._stage))
        if np.allclose(arr, arr[0], rtol=0.0, atol=1e-12):
            return float(arr[0])
        frame = pd.DataFrame(
            {
                "stage": self._stage,
                "block": self._block,
                "uid": np.full(len(arr), uid, dtype="int32"),
                "value": arr,
            }
        )
        self.rows.setdefault((cls, fld), []).append(frame)
        return fld

    def frames(self) -> dict[tuple[str, str], pd.DataFrame]:
        """The accumulated tables."""
        return {k: pd.concat(v, ignore_index=True) for k, v in self.rows.items()}


def _per_stage(values: list[float]) -> float | list[float]:
    if all(abs(v - values[0]) <= 1e-12 for v in values):
        return float(values[0])
    return [float(v) for v in values]


_TRUE_FLAGS = frozenset({"true", "t", "1", "1.0", "yes", "y", "on"})
_FALSE_FLAGS = frozenset({"false", "f", "0", "0.0", "no", "n", "off"})


def _flag(
    value: object,
    default: bool = False,
    *,
    what: str = "flag",
    warn: Callable[[str], None] | None = None,
) -> bool:
    """A boolean cell of an AMEBA table.

    An empty cell (NaN / None / "") is the column's *default*, not False:
    ``str(nan)`` used to read as False, so an empty ``connected`` dropped
    the element and an empty ``ess_intrastage_balance`` turned off the
    daily cycle.  A value that is neither true nor false also falls back
    to *default*, with a warning (through *warn*, else the logger).
    """
    if isinstance(value, (bool, np.bool_)):
        return bool(value)
    if value is None or (isinstance(value, (float, np.floating)) and np.isnan(value)):
        return default
    text = str(value).strip().lower()
    if text in ("", "nan", "none", "<na>"):
        return default
    if text in _TRUE_FLAGS:
        return True
    if text in _FALSE_FLAGS:
        return False
    msg = f"unparseable {what} value {value!r}: using the default {default}"
    if warn is not None:
        warn(msg)
    else:
        logger.warning("%s", msg)
    return default


def _num(value: object, default: float = 0.0) -> float:
    try:
        out = float(value)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return default
    return default if np.isnan(out) else out


class _Builder:  # pylint: disable=too-many-instance-attributes
    """Stateful conversion of one package."""

    def __init__(self, pkg: AmebaPackage, opts: ConvertOptions) -> None:
        self.pkg = pkg
        self.opts = opts
        self.warnings: list[str] = []
        cfg = pkg.time_config()
        self.tuple = self._scenario_tuple(cfg.tuples)
        system = pkg.table("System")
        self.system = system.iloc[0] if len(system) else pd.Series(dtype=object)
        self.rate = (
            opts.discount_rate
            if opts.discount_rate is not None
            else _num(self.system.get("interest_rate"), 0.0)
        )
        years = sorted({int(str(t)[:4]) for t in cfg.stages["start"]})
        self.all_years = years
        self.grid = build_time_grid(
            years,
            years=opts.years,
            months=opts.months,
            hours_per_block=opts.hours_per_block,
            discount_rate=self.rate,
            weighting=opts.year_weighting,
            last_year_span=opts.last_year_span,
        )
        self.tables = _Tables(self.grid)
        self.nst = len(self.grid.stages)
        self.nbl = self.grid.blocks_per_stage
        # (stage, block, hour) timestamps and per-stage dates
        self.stamps = np.stack([self.grid.stamps(s) for s in self.grid.stages])
        self.stage_dates = np.array(
            [
                np.datetime64(f"{s.year:04d}-{s.month:02d}-01T00:00", "m")
                for s in self.grid.stages
            ]
        )
        self.series: dict[str, Series | None] = {}
        self.sys: dict[str, list[dict[str, Any]]] = {}
        self.uids: dict[str, int] = {}
        self.tech_rows: list[dict[str, Any]] = []
        self.bus_names: set[str] = set()

    # ------------------------------------------------------------------
    def _scenario_tuple(self, tuples: pd.DataFrame) -> pd.Series:
        if tuples.empty:
            return pd.Series(dtype=object)
        if self.opts.scenario is None:
            return tuples.iloc[0]
        hit = tuples[tuples["name"].astype(str) == self.opts.scenario]
        if hit.empty:
            raise ValueError(
                f"scenario tuple {self.opts.scenario!r} not in "
                f"{list(tuples['name'].astype(str))}"
            )
        return hit.iloc[0]

    def get_series(self, param: str) -> Series | None:
        """A series of the package for the selected scenario tuple."""
        if param not in self.series:
            scen = self.tuple.get(param) if param in self.tuple.index else None
            self.series[param] = self.pkg.series(
                param,
                None if scen is None or pd.isna(scen) else str(scen),
                cyclic=param in CYCLIC_PARAMS,
            )
        return self.series[param]

    def block_values(
        self, series: Series, name: str, default: float | None = None
    ) -> np.ndarray:
        """Stage × block averages of *name* over the hours of each block."""
        flat = self.stamps.reshape(-1)
        vals = series.at(name, flat, default=default).reshape(self.stamps.shape)
        return vals.mean(axis=2)

    def stage_values(
        self, series: Series, name: str, default: float | None = None
    ) -> np.ndarray:
        """One value per stage (at the first hour of the stage's month)."""
        return series.at(name, self.stage_dates, default=default)

    def add(self, cls: str, item: dict[str, Any]) -> int:
        """Append an element; returns its uid."""
        arr = self.sys.setdefault(cls, [])
        uid = len(arr) + 1
        arr.insert(len(arr), {"uid": uid, **item})
        return uid

    def _next_uid(self, cls: str) -> int:
        """The uid the next element of *cls* gets."""
        return len(self.sys.get(cls, [])) + 1

    def warn(self, msg: str) -> None:
        """Record and log a conversion warning."""
        self.warnings.append(msg)
        logger.warning("%s", msg)

    # ------------------------------------------------------------------
    def active_window(self, row: pd.Series) -> np.ndarray:
        """Per-stage in-service flag of an element (start/end times)."""
        s0, e0 = parse_times(
            [
                row.get("start_time", "1970-01-01-00:00"),
                row.get("end_time", "3000-01-01-00:00"),
            ]
        ).astype("datetime64[m]")
        # a stage counts as in service when the element is in service on
        # the first day of the month it represents
        return (self.stage_dates >= s0) & (self.stage_dates < e0)

    def first_build_stage(self, row: pd.Series) -> np.ndarray:
        """Per-stage flag: candidate may be built at this stage."""
        active = self.active_window(row)
        firsts = {self.grid.first_stage_of_year(y).uid for y in self.grid.years}
        uids = np.array([s.uid for s in self.grid.stages])
        return active & np.isin(uids, list(firsts))

    def annual_cost(
        self, row: pd.Series, cost_col: str, series_name: str | None
    ) -> list[float]:
        """Annuity [USD/MW-year] of a candidate per stage."""
        life = _num(row.get("lifetime"), 30.0) or 30.0
        base = _num(row.get(cost_col), 0.0)
        ser = self.get_series(series_name) if series_name else None
        name = str(row["name"])
        if ser is not None and name in ser:
            costs = self.stage_values(ser, name, default=base)
        else:
            costs = np.full(self.nst, base)
        scale = 1000.0 * crf(self.rate, life) * self.grid.capex_factor
        return [float(c) * scale for c in costs]

    def derate(self, row: pd.Series) -> np.ndarray:
        """Per-stage availability (1 - unavailability)(1 - forced outage)."""
        unav = _num(row.get("unavailability"), 0.0)
        ser = self.get_series("unavailability")
        name = str(row["name"])
        if ser is not None and name in ser:
            u = self.stage_values(ser, name, default=unav)
        else:
            u = np.full(self.nst, unav)
        forced = _num(row.get("forced_outage_rate"), 0.0)
        return (1.0 - u) * (1.0 - forced)

    @staticmethod
    def net_factor(row: pd.Series) -> float:
        """Net injection per MW generated, ``1 - auxserv``.

        AMEBA generation is gross: a unit injects ``(1 - auxserv)`` of it
        at its busbar (the bus balances of the published run close only
        so).  gtopt models the net injection: capacity times this factor,
        cost and emission rate per MWh divided by it.
        """
        aux = min(max(_num(row.get("auxserv"), 0.0), 0.0), 0.5)
        return 1.0 - aux

    def pmax_nominal(self, row: pd.Series) -> np.ndarray:
        """Per-stage nominal pmax (``pmax`` series overrides the table)."""
        pmax = _num(row.get("pmax"), 0.0)
        ser = self.get_series("pmax")
        name = str(row["name"])
        if ser is not None and name in ser:
            return self.stage_values(ser, name, default=pmax)
        return np.full(self.nst, pmax)

    def expansion(
        self,
        row: pd.Series,
        capmax: float,
        series_name: str | None = "gen_inv_cost",
        cost_col: str = "gen_inv_cost",
    ) -> dict[str, Any]:
        """Expansion fields of a dimensioned candidate."""
        allowed = self.first_build_stage(row)
        if not allowed.any():
            self.warn(
                f"candidate {row.get('name', '?')} cannot be built in the "
                "selected years: dropped"
            )
            return {}
        fom = _num(row.get("fom_cost"), 0.0) * 1000.0 * self.grid.capex_factor
        out: dict[str, Any] = {
            "capacity": 0.0,
            "expcap": 1.0,
            "expmod": [float(capmax) if a else 0.0 for a in allowed],
            "capmax": float(capmax),
            "annual_capcost": _per_stage(self.annual_cost(row, cost_col, series_name)),
        }
        if fom > 0.0:
            out["fixed_om_cost"] = fom
        # in service from the first stage it may be built until its end
        # time: an expandable battery is not bounded by its (not yet
        # existing) power axis before its first expansion stage
        active = np.maximum.accumulate(allowed) & self.active_window(row)
        if not active.all():
            out["active"] = [int(a) for a in active]
        return out

    def flag(self, row: pd.Series, col: str, default: bool = False) -> bool:
        """Boolean cell *col* of *row*; empty -> *default* (see :func:`_flag`)."""
        return _flag(row.get(col), default, what=col, warn=self.warn)

    def is_candidate(self, row: pd.Series) -> bool:
        """A continuous expansion candidate of AMEBA."""
        return self.flag(row, "candidate") and self.flag(row, "dimensioned")

    def tech(
        self, element: str, cls: str, tech: str, bus: str = "", net: float = 1.0
    ) -> None:
        """Record the AMEBA technology of a gtopt element.

        *net* is the net injection per gross MW (``1 - auxserv``): the
        comparison divides gtopt's (net) generation by it to report AMEBA's
        gross generation.
        """
        self.tech_rows.append(
            {"class": cls, "name": element, "technology": tech, "bus": bus, "net": net}
        )

    # ------------------------------------------------------------------
    def buses(self) -> None:
        """Busbars."""
        ref = str(self.system.get("busbar_ref", ""))
        for _, row in self.pkg.table("Busbar").iterrows():
            name = str(row["name"])
            item: dict[str, Any] = {"name": name}
            if name == ref:
                item["reference_theta"] = 0.0
            self.add("bus_array", item)
            self.bus_names.add(name)

    def check_bus(self, row: pd.Series, col: str = "busbar") -> str | None:
        """The bus of *row*, or ``None`` (with a warning) when unknown."""
        bus = str(row.get(col, ""))
        if bus not in self.bus_names:
            self.warn(f"{row['name']}: unknown busbar {bus!r}; element skipped")
            return None
        return bus

    def lines(self) -> None:
        """Branches."""
        for _, row in self.pkg.table("Branch").iterrows():
            if not self.flag(row, "connected", True):
                continue
            name = str(row["name"])
            bus_a = self.check_bus(row, "busbari")
            bus_b = self.check_bus(row, "busbarf")
            if bus_a is None or bus_b is None:
                continue
            item: dict[str, Any] = {"name": name, "bus_a": bus_a, "bus_b": bus_b}
            losses = self.flag(row, "losses") and self.opts.line_losses == "data"
            if self.is_candidate(row):
                cap = _num(row.get("max_flow"), 0.0)
                exp = self.expansion(row, cap, None, "branch_inv_cost")
                if not exp:
                    continue
                item.update(exp)
                if self.opts.candidate_kvl == "disjunctive" and self.flag(row, "dc"):
                    item["reactance"] = _num(row.get("x"))
                item["line_losses_mode"] = "none"
            else:
                active = self.active_window(row)
                if not active.any():
                    continue
                fab = _num(row.get("max_flow"), 0.0)
                fba = _num(row.get("max_flow_reverse"), fab)
                item["tmax_ab"] = self._stage_sched(
                    "Line", "tmax_ab", np.where(active, fab, 0.0)
                )
                item["tmax_ba"] = self._stage_sched(
                    "Line", "tmax_ba", np.where(active, fba, 0.0)
                )
                if self.flag(row, "dc") and _num(row.get("x")) > 0.0:
                    item["reactance"] = _num(row.get("x"))
                if losses and _num(row.get("r")) > 0.0:
                    item["resistance"] = _num(row.get("r"))
                else:
                    item["line_losses_mode"] = "none"
            self.add("line_array", item)

    def _stage_sched(self, cls: str, fld: str, per_stage: np.ndarray) -> Any:
        """A TB field from per-stage values (repeated over the blocks)."""
        values = np.repeat(
            np.asarray(per_stage, dtype=float)[:, None], self.nbl, axis=1
        )
        uid = len(self.sys.get(_ARRAY[cls], [])) + 1
        return self.tables.sched(cls, fld, uid, values)

    # ------------------------------------------------------------------
    def demands(self) -> None:
        """Loads: the ``demand`` series, optional projection factor and
        network-loss allowance."""
        demand = self.get_series("demand")
        factor = self.get_series("factor") if self.opts.load_projection else None
        if demand is None:
            raise ValueError("the package has no demand series")
        allowance = self.opts.demand_loss_allowance
        if not 0.0 <= allowance < 1.0:
            raise ValueError(
                f"demand loss allowance must be in [0, 1), got {allowance}"
            )
        uplift = 1.0 / (1.0 - allowance)
        for _, row in self.pkg.table("Load").iterrows():
            if not self.flag(row, "connected", True):
                continue
            name = str(row["name"])
            bus = self.check_bus(row)
            if bus is None:
                continue
            if name in demand:
                values = self.block_values(demand, name)
            else:
                values = np.full((self.nst, self.nbl), _num(row.get("demand")))
            proj = str(row.get("projection_type", ""))
            if factor is not None and proj in factor:
                values = values * self.block_values(factor, proj)[:, :]
            active = self.active_window(row)
            values = values * active[:, None] * uplift
            if not values.any():
                continue
            uid = len(self.sys.get("demand_array", [])) + 1
            item: dict[str, Any] = {
                "name": name,
                "bus": bus,
                "lmax": self.tables.sched("Demand", "lmax", uid, values),
            }
            voll = _num(row.get("voll"), 0.0)
            if voll > 0.0:
                item["fcost"] = voll
            self.add("demand_array", item)

    # ------------------------------------------------------------------
    def emission_zone(self) -> str | None:
        """The CO2 zone priced at ``co2_emission_tax``."""
        ser = self.get_series("co2_emission_tax")
        tax0 = _num(self.system.get("co2_emission_tax"), 0.0)
        if ser is not None and ser.names:
            prices = self.stage_values(ser, ser.names[0], default=tax0)
        else:
            prices = np.full(self.nst, tax0)
        self.add("emission_array", {"name": "co2"})
        self.add(
            "emission_zone_array",
            {"name": "co2_tax", "emission": "co2", "price": _per_stage(list(prices))},
        )
        return "co2_tax"

    def _generator(
        self,
        row: pd.Series,
        tech: str,
        *,
        gcost: Any = 0.0,
        profile: np.ndarray | None = None,
        extra: dict[str, Any] | None = None,
    ) -> int | None:
        """A generator (existing or candidate) with derating and profile.

        *profile* (stages × blocks, p.u.) multiplies the available
        capacity (renewable resource); the derating multiplies both.
        """
        name = str(row["name"])
        bus = self.check_bus(row)
        if bus is None:
            return None
        derate = self.derate(row) * self.net_factor(row)
        shape = np.ones((self.nst, self.nbl)) if profile is None else profile
        factor = shape * derate[:, None]
        uid = len(self.sys.get("generator_array", [])) + 1
        item: dict[str, Any] = {"name": name, "bus": bus, "gcost": gcost}
        if self.is_candidate(row):
            capmax = _num(row.get("pmax"), 0.0)
            exp = self.expansion(row, capmax)
            if not exp or capmax <= 0.0:
                return None
            item.update(exp)
            prof = self.tables.sched(
                "GeneratorProfile",
                "profile",
                self._next_uid("generator_profile_array"),
                factor,
            )
            self.add(
                "generator_profile_array",
                {"name": f"{name}_prof", "generator": name, "profile": prof},
            )
        else:
            pmax = self.pmax_nominal(row) * self.active_window(row)
            if pmax.max() <= self.opts.min_unit_mw:
                return None
            if profile is None:
                item["pmax"] = self.tables.sched(
                    "Generator",
                    "pmax",
                    uid,
                    np.repeat((pmax * derate)[:, None], self.nbl, axis=1),
                )
            else:
                item["capacity"] = _per_stage(list(pmax))
                prof = self.tables.sched(
                    "GeneratorProfile",
                    "profile",
                    self._next_uid("generator_profile_array"),
                    factor,
                )
                self.add(
                    "generator_profile_array",
                    {"name": f"{name}_prof", "generator": name, "profile": prof},
                )
        if extra:
            item.update(extra)
        got = self.add("generator_array", item)
        self.tech(name, "Generator", tech, bus, self.net_factor(row))
        return got

    def _check_fuel_price(
        self,
        row: pd.Series,
        fuel: str,
        fprice: dict[Any, Any],
        price_ser: Any,
    ) -> None:
        """Warn when a fuel-burning unit would be priced at 0 silently.

        An unknown ``fuel_name`` or a Fuel row with an empty
        ``fuel_price`` (and no ``fuel_price`` series) used to give the unit
        a zero fuel cost without a word.
        """
        if _num(row.get("heatrate_avg")) <= 0.0:
            return
        if price_ser is not None and fuel in price_ser:
            return
        name = row.get("name", "?")
        if fuel not in fprice:
            self.warn(
                f"ThermalGenerator {name}: fuel_name {fuel!r} is not in the Fuel "
                "table; its fuel cost is 0"
            )
        elif np.isnan(_num(fprice.get(fuel), np.nan)):
            self.warn(
                f"ThermalGenerator {name}: fuel {fuel!r} has no fuel_price "
                "(empty cell, no fuel_price series); its fuel cost is 0"
            )

    def thermals(self, zone: str | None) -> None:
        """Thermal units: fuel cost per year, CO2 rate."""
        fuels = self.pkg.table("Fuel")
        ftype = dict(zip(fuels["name"], fuels.get("fuel_type", ""), strict=False))
        fprice = dict(zip(fuels["name"], fuels.get("fuel_price", 0.0), strict=False))
        price_ser = self.get_series("fuel_price")
        for _, row in self.pkg.table("ThermalGenerator").iterrows():
            if not self.flag(row, "connected", True):
                continue
            fuel = str(row.get("fuel_name", ""))
            tech = FUEL_TECH.get(str(ftype.get(fuel, "")).lower(), "Thermal")
            self._check_fuel_price(row, fuel, fprice, price_ser)
            if price_ser is not None and fuel in price_ser:
                price = self.stage_values(
                    price_ser, fuel, default=_num(fprice.get(fuel))
                )
            else:
                price = np.full(self.nst, _num(fprice.get(fuel)))
            net = self.net_factor(row)
            cost = (
                _num(row.get("vomc_avg")) + _num(row.get("heatrate_avg")) * price
            ) / net
            uid = len(self.sys.get("generator_array", [])) + 1
            gcost = self.tables.sched(
                "Generator", "gcost", uid, np.repeat(cost[:, None], self.nbl, axis=1)
            )
            extra: dict[str, Any] = {}
            rate = _num(row.get("co2_emission")) / net
            if zone and rate > 0.0:
                extra["emissions"] = [{"zone": zone, "emission": "co2", "rate": rate}]
            got = self._generator(row, tech, gcost=gcost, extra=extra)
            if got is None:
                self._drop_table_rows("Generator", uid)
            elif not self.is_candidate(row):
                self._commitment(row)
            self.reserve_offer(row)

    def _commitment(self, row: pd.Series) -> None:
        """Minimum stable output of an existing thermal unit.

        Floor ``pmin`` derated like ``pmax`` (and net of auxiliary
        consumption) per stage; ``flex = stage_block_scenario`` units get
        one status per stage, the others one per block.
        """
        mode = self.opts.thermal_commitment
        pmin = _num(row.get("pmin"), 0.0)
        if mode == "none" or pmin <= 0.0:
            return
        pmax = self.pmax_nominal(row) * self.active_window(row)
        derate = self.derate(row) * self.net_factor(row)
        floor = np.minimum(pmin, pmax) * derate
        name = str(row["name"])
        item: dict[str, Any] = {
            "name": f"{name}_uc",
            "generator": name,
            "pmin": _per_stage(list(floor)),
            "initial_status": 0.0,
        }
        if mode == "relaxed":
            item["relax"] = True
        if str(row.get("flex", "")).strip() == "stage_block_scenario":
            item["commitment_period"] = STAGE_COMMITMENT_PERIOD
        else:
            # hourly status: AMEBA's minimum up / down times [h] and
            # shut-down cost (a per-stage status has no inner transition)
            for src, dst in (
                ("minuptime", "min_up_time"),
                ("mindntime", "min_down_time"),
                ("shutdncost", "shutdown_cost"),
            ):
                value = _num(row.get(src), 0.0)
                if value > 0.0:
                    item[dst] = value
        start = _num(row.get("startcost"), 0.0)
        if start > 0.0:
            item["startup_cost"] = start
        self.add("commitment_array", item)

    def zone_profile(
        self, row: pd.Series, power: Series | None, upper: float | None
    ) -> np.ndarray:
        """Stage × block profile [p.u.] of the unit's ``zone``.

        The ``power`` series first, then the static ``power`` of the
        ``Profile`` table, else a flat 1.0 with a warning.
        """
        zone = str(row.get("zone", ""))
        if power is not None and zone in power:
            return np.clip(self.block_values(power, zone), 0.0, upper)
        table = self.pkg.table("Profile")
        hit = table[table["name"] == zone] if "power" in table.columns else table[:0]
        if len(hit):
            value = _num(hit.iloc[0]["power"])
        else:
            self.warn(f"{row['name']}: no profile {zone!r}; flat 1.0 used")
            value = 1.0
        return np.full((self.nst, self.nbl), value)

    def _drop_table_rows(self, cls: str, uid: int) -> None:
        """Forget the tables of an element that was not added."""
        for key, frames in self.tables.rows.items():
            if key[0] == cls:
                self.tables.rows[key] = [
                    f for f in frames if int(f["uid"].iloc[0]) != uid
                ]

    def renewables(self, cls: str, tech: str) -> None:
        """PV and wind units with their zone profiles."""
        power = self.get_series("power")
        for _, row in self.pkg.table(cls).iterrows():
            if not self.flag(row, "connected", True):
                continue
            profile = self.zone_profile(row, power, upper=1.0)
            uid = len(self.sys.get("generator_array", [])) + 1
            if (
                self._generator(
                    row,
                    tech,
                    gcost=_num(row.get("vomc_avg")) / self.net_factor(row),
                    profile=profile,
                    extra={"type": VRE_TYPE[tech]},
                )
                is None
            ):
                self._drop_table_rows("Generator", uid)
            self.reserve_offer(row)

    # ------------------------------------------------------------------
    def reserve_offer(self, row: pd.Series, gen_name: str | None = None) -> None:
        """Queue the reserve offers of a unit (built in :meth:`reserves`)."""
        if not self.opts.reserves:
            return
        name = gen_name or str(row["name"])
        if not any(g["name"] == name for g in self.sys.get("generator_array", [])[-3:]):
            return
        offer = {
            "primary": (_num(row.get("rpmax_up")), _num(row.get("rpmax_down"))),
            "secondary": (_num(row.get("rsmax_up")), _num(row.get("rsmax_down"))),
        }
        self._offers.append((name, offer))

    _offers: list[tuple[str, dict[str, tuple[float, float]]]]

    def reserves(self) -> None:
        """Control-area reserve requirements and unit offers."""
        if not self.opts.reserves:
            return
        areas = self.pkg.table("ControlArea")
        if areas.empty:
            return
        area = areas.iloc[0]
        reqs = {
            "primary": (_num(area.get("rpreq_up")), _num(area.get("rpreq_down"))),
            "secondary": (_num(area.get("rsreq_up")), _num(area.get("rsreq_down"))),
        }
        zones = {}
        for kind, (up, dn) in reqs.items():
            if up <= 0.0 and dn <= 0.0:
                continue
            zname = f"{area['name']}_{kind}"
            item: dict[str, Any] = {"name": zname}
            if up > 0.0:
                item["urreq"] = up
            if dn > 0.0:
                item["drreq"] = dn
            self.add("reserve_zone_array", item)
            zones[kind] = (zname, up > 0.0, dn > 0.0)
        for gen, offer in self._offers:
            for kind, (up, dn) in offer.items():
                if kind not in zones:
                    continue
                zname, zup, zdn = zones[kind]
                prov: dict[str, Any] = {
                    "name": f"{gen}_{kind}",
                    "generator": gen,
                    "reserve_zones": [zname],
                    "shared_headroom": True,
                    "ur_provision_factor": 1.0,
                    "dr_provision_factor": 1.0,
                }
                if zup and up > 0.0:
                    prov["urmax"] = up
                if zdn and dn > 0.0:
                    prov["drmax"] = dn
                if "urmax" in prov or "drmax" in prov:
                    self.add("reserve_provision_array", prov)
        self._vre_secondary_rule(reqs["secondary"], zones)

    def _vre_secondary_rule(
        self,
        req: tuple[float, float],
        zones: dict[str, tuple[str, bool, bool]],
    ) -> None:
        """AMEBA's secondary requirement ``rsreq + a·PV + b·wind`` [MW].

        The published run holds, in every block, up and down secondary
        reserve of exactly ``60 + 0.1 × PV gen + 0.2 × wind gen`` (a least
        squares fit of ``di_generation`` against ``di_system`` leaves no
        residual), a rule of AMEBA not stored in the input package.
        """
        rule = self.opts.secondary_reserve_vre
        if rule is None or "secondary" not in zones:
            return
        names = [
            p["name"]
            for p in self.sys.get("reserve_provision_array", [])
            if p["reserve_zones"] == [zones["secondary"][0]]
        ]
        if not names:
            return
        pv, wind = rule
        ids = ", ".join(f"'{n}'" for n in names)
        vre = (
            f"{pv:.10g} * sum(generator(all : type = '{VRE_TYPE['PV']}').generation)"
            f" - {wind:.10g} * sum(generator(all : type = '{VRE_TYPE['Wind']}')"
            ".generation)"
        )
        for (attr, base), field_name in zip(
            (("up", req[0]), ("dn", req[1])), ("urmax", "drmax"), strict=True
        ):
            if not any(
                field_name in p
                for p in self.sys["reserve_provision_array"]
                if p["name"] in set(names)
            ):
                continue
            self.add(
                "user_constraint_array",
                {
                    "name": f"secondary_vre_{attr}",
                    "expression": (
                        f"sum(reserve_provision({ids}).{attr}) - {vre} >= {base:.10g}"
                    ),
                },
            )

    # ------------------------------------------------------------------
    def batteries(self) -> None:
        """ESS candidates and existing units as gtopt batteries."""
        for _, row in self.pkg.table("ESS").iterrows():
            if not self.flag(row, "connected", True):
                continue
            name = str(row["name"])
            bus = self.check_bus(row)
            if bus is None:
                continue
            pmax = _num(row.get("pmax"))
            pmaxc = _num(row.get("ess_pmaxc"), pmax) or pmax
            emax = _num(row.get("ess_emax"))
            if pmax <= 0.0 or emax <= 0.0:
                continue
            # AMEBA derates the charge and discharge power by
            # (1 - unavailability)(1 - forced_outage_rate), not the energy
            # (published run: ESS_Cumbre500_4h built 318.7 MW, charges and
            # discharges at most 302.0 MW, stores up to 4 × 318.7 MWh)
            derate = float(self.derate(row).min())
            if derate <= 0.0:
                # unavailability or forced outage of 1 in some stage: the
                # power axis would divide by 0 (power_annual_capcost,
                # energy_power_ratio) and the unit never delivers
                self.warn(
                    f"{name}: availability (1 - unavailability)(1 - forced "
                    f"outage) reaches {derate:g}: battery dropped"
                )
                continue
            hours_per_block = self.opts.hours_per_block
            if emax / pmax < hours_per_block:
                # a block of H hours lets an h-hour store (h < H) deliver
                # only h/H of its power on average: its arbitrage value is
                # cut (published run, 2 h ESS at Polpaico500 2040 CMg:
                # 38.9 kUSD/MW-yr hourly vs 21.2 kUSD/MW-yr in 4 h blocks)
                self.warn(
                    f"{name}: {emax / pmax:g} h storage shorter than the "
                    f"{hours_per_block} h blocks: its value is understated"
                )
            item: dict[str, Any] = {
                "name": name,
                "bus": bus,
                "input_efficiency": _num(row.get("ess_effc"), 1.0),
                "output_efficiency": _num(row.get("ess_effd"), 1.0),
                "annual_standing_loss": 0.0,
                "emin": _num(row.get("ess_emin")),
                "pmax_charge": pmaxc * derate,
                "pmax_discharge": pmax * derate,
            }
            if self.flag(row, "ess_intrastage_balance", True):
                item["daily_cycle"] = True
            else:
                item["daily_cycle"] = False
                item["use_state_variable"] = True
                item["eini"] = min(_num(row.get("ess_eini")), emax)
            if self.is_candidate(row):
                exp = self.expansion(row, pmax)
                if not exp:
                    continue
                hours = emax / pmax
                # power axis in available MW: one module = 1 MW built
                # (AMEBA's investment unit) = derate MW of usable power
                cost = exp["annual_capcost"]
                item.update(
                    {
                        "capacity": 0.0,
                        "expcap": hours,
                        "expmod": exp["expmod"],
                        "capmax": emax,
                        "annual_capcost": 0.0,
                        "power_capacity": 0.0,
                        "power_expcap": derate,
                        "power_expmod": exp["expmod"],
                        "power_capmax": pmax * derate,
                        "power_annual_capcost": (
                            [c / derate for c in cost]
                            if isinstance(cost, list)
                            else cost / derate
                        ),
                        "energy_power_ratio": hours / derate,
                    }
                )
                if "fixed_om_cost" in exp:
                    item["power_fixed_om_cost"] = exp["fixed_om_cost"] / derate
                if "active" in exp:
                    item["active"] = exp["active"]
                # the power rating comes from the power axis
                del item["pmax_charge"], item["pmax_discharge"]
                if not item["daily_cycle"]:
                    item["eini"] = 0.0
            else:
                active = self.active_window(row)
                if not active.any():
                    continue
                if not active.all():
                    item["active"] = [int(a) for a in active]
                item["emax"] = emax
                item["capacity"] = emax
            self.add("battery_array", item)
            self.tech(name, "Battery", "ESS", bus, derate)

    def csp(self) -> None:
        """CSP: solar field -> thermal storage -> power block.

        Traditional battery definition: the field Generator and the charge
        Demand sit on an internal bus, the power block is the discharge
        Generator on the AMEBA busbar (it carries the investment cost).
        User constraints size the field (solar multiple) and the storage
        (hours) from the power block.
        """
        power = self.get_series("power")
        for _, row in self.pkg.table("CSPGenerator").iterrows():
            if not self.flag(row, "connected", True):
                continue
            name = str(row["name"])
            bus = self.check_bus(row)
            if bus is None:
                continue
            if not self.is_candidate(row):
                self.warn(f"{name}: existing CSP not modelled (only candidates)")
                continue
            pmax = _num(row.get("pmax"))
            hours = _num(row.get("hrs_storage"))
            exp = self.expansion(row, pmax)
            if not exp or pmax <= 0.0 or hours <= 0.0:
                if hours <= 0.0:
                    self.warn(f"{name}: CSP without storage hours skipped")
                continue
            profile = self.zone_profile(row, power, upper=None)
            act = {"active": exp["active"]} if "active" in exp else {}
            sm = _num(row.get("solar_multiple"), 1.0) or 1.0
            eff_field = _num(row.get("eff_se"), 1.0) * _num(row.get("eff_fe"), 1.0)
            ibus = f"{name}_csp_bus"
            self.add("bus_array", {"name": ibus})
            self.bus_names.add(ibus)
            field_name = f"{name}_field"
            fuid = self._next_uid("generator_profile_array")
            fprof = self.tables.sched(
                "GeneratorProfile", "profile", fuid, profile * eff_field
            )
            allowed = [e > 0 for e in exp["expmod"]]
            self.add(
                "generator_array",
                {
                    "name": field_name,
                    "bus": ibus,
                    "gcost": 0.0,
                    "capacity": 0.0,
                    "expcap": 1.0,
                    "expmod": [sm * pmax if a else 0.0 for a in allowed],
                    "capmax": sm * pmax,
                    "annual_capcost": 0.0,
                    **act,
                },
            )
            self.add(
                "generator_profile_array",
                {
                    "name": f"{field_name}_prof",
                    "generator": field_name,
                    "profile": fprof,
                },
            )
            self.add(
                "generator_array",
                {"name": name, "bus": bus, "gcost": _num(row.get("vomc_avg")), **exp},
            )
            self.tech(name, "Generator", "CSP", bus)
            self.reserve_offer(row)
            charge = f"{name}_charge"
            self.add(
                "demand_array",
                {
                    "name": charge,
                    "bus": ibus,
                    "lmax": sm * pmax,
                    "fcost": 0.0,
                    **act,
                },
            )
            tes = f"{name}_tes"
            self.add(
                "battery_array",
                {
                    "name": tes,
                    "input_efficiency": _num(row.get("eff_c"), 1.0),
                    "output_efficiency": _num(row.get("eff_d"), 1.0),
                    "annual_standing_loss": 0.0,
                    "emin": 0.0,
                    "daily_cycle": True,
                    "capacity": 0.0,
                    "expcap": 1.0,
                    "expmod": [hours * pmax if a else 0.0 for a in allowed],
                    "capmax": hours * pmax,
                    "annual_capcost": 0.0,
                    **act,
                },
            )
            self.add(
                "converter_array",
                {
                    "name": tes,
                    "battery": tes,
                    "generator": name,
                    "demand": charge,
                    **act,
                },
            )
            for tag, expr in (
                (
                    "field",
                    f"generator('{field_name}').capainst"
                    f" = {sm:.10g} * generator('{name}').capainst",
                ),
                (
                    "tes",
                    f"battery('{tes}').capainst"
                    f" = {hours:.10g} * generator('{name}').capainst",
                ),
            ):
                self.add(
                    "user_constraint_array",
                    {"name": f"{name}_{tag}", "expression": expr},
                )

    # ------------------------------------------------------------------
    def hydro(self) -> None:  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
        """Hydro network, hydro units, pumps."""
        conns = self.pkg.table("HydroConnection")
        dams = self.pkg.table("Dam")
        nodes = self.pkg.table("HydroNode")
        groups = self.pkg.table("HydroGroup")
        junctions: dict[str, dict[str, Any]] = {}
        for frame in (dams, nodes, groups):
            for _, row in frame.iterrows():
                junctions[str(row["name"])] = {"name": str(row["name"])}
        sea = {
            str(r["name"])
            for _, r in nodes.iterrows()
            if not self.flag(r, "formulate_bal", True)
        }
        units = self.pkg.table("HydroGenerator")
        by_group: dict[str, list[pd.Series]] = {}
        for _, row in units.iterrows():
            if self.flag(row, "connected", True):
                by_group.setdefault(str(row.get("hydro_group_name", "")), []).append(
                    row
                )
        rated = self._rated_hydro_groups(by_group, conns, set(dams["name"]))
        for group in rated:
            junctions.pop(group, None)
        outlet: dict[str, str] = {}
        spills: set[str] = set()
        for _, c in conns.iterrows():
            if str(c["ini"]) in rated:
                continue
            if c["h_type"] == "turbinated":
                outlet[str(c["ini"])] = str(c["end"])
            if c["h_type"] in ("spilled", "waterway"):
                spills.add(str(c["ini"]))
        # junction drains: groups without a spill path, and the sea
        for jname, junc in junctions.items():
            if jname in sea or (jname in set(groups["name"]) and jname not in spills):
                junc["drain"] = True
        for junc in junctions.values():
            self.add("junction_array", junc)
        inflow = self.get_series("inflows_qm3")
        inflow_tab = self.pkg.table("Inflow")
        inflow_static = dict(
            zip(inflow_tab["name"], inflow_tab.get("inflows_qm3", 0.0), strict=False)
        )
        irr = self.get_series("irrigations_qm3")
        irr_tab = self.pkg.table("Irrigation")
        voli = dict(zip(irr_tab["name"], irr_tab.get("voli", 0.0), strict=False))
        dam_rows = {str(r["name"]): r for _, r in dams.iterrows()}
        overflow: dict[str, str] = {}
        filt: list[tuple[str, str]] = []
        rated_inflow: dict[str, np.ndarray] = {}
        for _, c in conns.iterrows():
            kind = str(c["h_type"])
            ini, end = str(c["ini"]), str(c["end"])
            name = str(c["name"])
            if ini in rated:
                continue
            fmax = _num(c.get("h_max_flow"), UNLIMITED)
            fmin = _num(c.get("h_min_flow"), 0.0)
            if kind == "inflow":
                if end not in junctions and end not in rated:
                    self.warn(f"{name}: inflow to unknown node {end!r}")
                    continue
                if inflow is not None and ini in inflow:
                    vals = self.block_values(inflow, ini)
                else:
                    vals = np.full((self.nst, self.nbl), _num(inflow_static.get(ini)))
                if end in rated:
                    rated_inflow[end] = rated_inflow.get(end, 0.0) + vals
                    continue
                if not vals.any():
                    continue
                uid = len(self.sys.get("flow_array", [])) + 1
                self.add(
                    "flow_array",
                    {
                        "name": f"{ini}->{end}",
                        "junction": end,
                        "direction": 1,
                        "discharge": self.tables.sched("Flow", "discharge", uid, vals),
                    },
                )
            elif kind in ("waterway", "released", "spilled"):
                if ini not in junctions or end not in junctions:
                    self.warn(f"{name}: {kind} between unknown nodes")
                    continue
                item: dict[str, Any] = {
                    "name": name,
                    "junction_a": ini,
                    "junction_b": end,
                }
                if fmax < UNLIMITED:
                    item["fmax"] = fmax
                if fmin > 0.0:
                    item["fmin"] = fmin
                self.add("waterway_array", item)
            elif kind == "overflow":
                overflow[ini] = end
            elif kind == "filtrated":
                filt.append((ini, end))
            elif kind == "irrigation":
                if irr is not None and end in irr:
                    target = self.block_values(irr, end)
                else:
                    target = np.zeros((self.nst, self.nbl))
                if not target.any():
                    continue
                uid = len(self.sys.get("flow_right_array", [])) + 1
                item = {
                    "name": end,
                    "purpose": "irrigation",
                    "junction_a": ini,
                    "direction": -1,
                    "target": self.tables.sched("FlowRight", "target", uid, target),
                    "fmax": self.tables.sched("FlowRight", "fmax", uid, target),
                }
                cost = _num(voli.get(end)) * self.opts.irrigation_cost_scale
                if cost > 0.0:
                    item["fcost"] = cost
                self.add("flow_right_array", item)
            elif kind in ("turbinated", "pumped"):
                continue
            else:
                self.warn(f"{name}: hydro connection type {kind!r} not mapped")
        self._reservoirs(dam_rows, overflow, filt)
        # table order, not set order: the generator uids must not depend
        # on PYTHONHASHSEED (two runs of one package wrote different cases)
        for group in [g for g in by_group if g in rated]:
            self._rated_hydro(by_group[group], rated_inflow.get(group))
            del by_group[group]
        self._hydro_units(by_group, outlet, conns, sea)

    def _rated_hydro_groups(
        self, by_group: dict[str, list[pd.Series]], conns: pd.DataFrame, dams: set[str]
    ) -> set[str]:
        """Hydro groups of sized (dimensioned) candidates fed only by inflows.

        Their inflow is given per unit of the full-size plant (``eff`` =
        ``pmax`` MW per m³/s: 1 m³/s runs the whole ``pmax``), so the water
        a build of ``x`` MW gets scales with ``x``.  A turbine on the
        whole inflow would hand a small build the full site's water (the
        published run builds none of the 75 candidates; with the full
        inflow gtopt built 806 MW at a ~100 % capacity factor).
        """
        fed: dict[str, set[str]] = {}
        for _, c in conns.iterrows():
            fed.setdefault(str(c["end"]), set()).add(str(c["h_type"]))
        return {
            group
            for group, rows in by_group.items()
            if group not in dams
            and fed.get(group, set()) == {"inflow"}
            and all(self.is_candidate(r) for r in rows)
        }

    def _rated_hydro(self, rows: list[pd.Series], inflow: np.ndarray | None) -> None:
        """Sized run-of-river candidates: generator with an inflow profile."""
        for row in rows:
            pmax = _num(row.get("pmax"))
            eff = _num(row.get("eff"), 1.0) or 1.0
            if inflow is None or pmax <= 0.0:
                self.warn(f"{row['name']}: sized hydro candidate without inflow")
                continue
            profile = np.clip(inflow * eff / pmax, 0.0, 1.0)
            net = self.net_factor(row)
            uid = len(self.sys.get("generator_array", [])) + 1
            if (
                self._generator(
                    row, "Hydro", gcost=_num(row.get("vomc_avg")) / net, profile=profile
                )
                is None
            ):
                self._drop_table_rows("Generator", uid)
                continue
            self.reserve_offer(row)

    def _reservoirs(
        self,
        dam_rows: dict[str, pd.Series],
        overflow: dict[str, str],
        filt: list[tuple[str, str]],
    ) -> None:
        polys = self.pkg.raw_series("filt_poly")
        poly = {}
        if polys is not None:
            poly = {str(r["name"]): r for _, r in polys.iterrows()}
        for dname, row in dam_rows.items():
            vmax = _num(row.get("vmax"))
            item: dict[str, Any] = {
                "name": dname,
                "junction": dname,
                "emin": _num(row.get("vmin")),
                "emax": vmax,
                "capacity": vmax,
                "eini": _num(row.get("vini")),
                "use_state_variable": True,
                "daily_cycle": False,
                "spill_mode": "overflow",
            }
            vend = _num(row.get("vend"))
            if vend > 0.0:
                item["efin"] = vend
                # AMEBA meets vend with a penalised artificial inflow
                # (non_physical_inflow): a soft terminal target priced at
                # the same penalty per hm³
                pen = _num(row.get("non_physical_inflow_penalty"))
                if self.flag(row, "non_physical_inflow") and pen > 0.0:
                    item["efin_cost"] = npi_cost(pen) / HM3_PER_FLOW_HOUR
            if dname in overflow:
                item["spill_junction"] = overflow[dname]
            vol_ovf = _num(row.get("vol_ovf"), vmax)
            if 0.0 < vol_ovf < vmax:
                item["spill_crest"] = vol_ovf
            self.add("reservoir_array", item)
            if self.opts.non_physical_inflow and self.flag(row, "non_physical_inflow"):
                pen = _num(row.get("non_physical_inflow_penalty"))
                self.add(
                    "flow_array",
                    {
                        "name": f"{dname}_nonphysical",
                        "junction": dname,
                        "direction": 1,
                        # no ``discharge``: an fcost-only Flow is a priced
                        # [0, +inf) slack on every gtopt version (before
                        # #1161 a discharge next to fcost pinned the flow
                        # at the discharge instead of capping it)
                        "fcost": npi_cost(pen),
                    },
                )
        for dname, end in filt:
            wname = f"filt_{dname}"
            self.add(
                "waterway_array",
                {"name": wname, "junction_a": dname, "junction_b": end},
            )
            p = poly.get(dname)
            slope = _num(p.get("b")) if p is not None else 0.0
            const = (
                _num(p.get("a"))
                if p is not None
                else _num(dam_rows[dname].get("filt_avg"))
            )
            self.add(
                "reservoir_seepage_array",
                {
                    "name": wname,
                    "waterway": wname,
                    "reservoir": dname,
                    "slope": slope,
                    "constant": const,
                },
            )

    def _hydro_units(
        self,
        by_group: dict[str, list[pd.Series]],
        outlet: dict[str, str],
        conns: pd.DataFrame,
        sea: set[str],
    ) -> None:
        pumped_to: dict[str, str] = {}
        for _, c in conns.iterrows():
            if c["h_type"] == "pumped" and str(c["ini"]) not in sea:
                pumped_to[str(c["ini"])] = str(c["end"])
        min_hydro = _num(self.system.get("minihydro_power_limit"), 20.0)
        for group, rows in by_group.items():
            for row in rows:
                name = str(row["name"])
                start = str(row.get("start_time", "1970"))[:4]
                mini = (
                    self.flag(row, "is_ncre")
                    and _num(row.get("pmax")) <= min_hydro
                    and start
                    >= str(self.system.get("minihydro_date_limit", "2007"))[:4]
                )
                net = self.net_factor(row)
                gid = self._generator(
                    row,
                    "Minihydro" if mini else "Hydro",
                    gcost=_num(row.get("vomc_avg")) / net,
                )
                if gid is None:
                    continue
                self.reserve_offer(row)
                eff = _num(row.get("eff"), 1.0) or 1.0
                turb: dict[str, Any] = {
                    "name": name,
                    "junction_a": group,
                    "generator": name,
                    "production_factor": eff * net,
                }
                if group in outlet:
                    turb["junction_b"] = outlet[group]
                gen_active = self.sys["generator_array"][gid - 1].get("active")
                if gen_active is not None:
                    turb["active"] = gen_active
                self.add("turbine_array", turb)
                if self.flag(row, "use_pump_mode") and group in pumped_to:
                    self._pump(row, group, pumped_to[group], sea, eff)

    def _pump(
        self, row: pd.Series, group: str, dam: str, sea: set[str], eff: float
    ) -> None:
        name = str(row["name"])
        if not sea:
            self.warn(f"{name}: pump mode without a sea node; pump skipped")
            return
        source = sorted(sea)[0]
        if not any(
            f["name"] == f"{source}_supply" for f in self.sys.get("flow_array", [])
        ):
            self.add(
                "flow_array",
                {
                    "name": f"{source}_supply",
                    "junction": source,
                    "direction": 1,
                    "discharge": SEA_SUPPLY,
                },
            )
        wname = f"{name}_pump"
        pmax_pump = _num(row.get("pmax_pump"), _num(row.get("pmax")))
        factor = eff / (_num(row.get("eff_pump"), 1.0) or 1.0)
        self.add(
            "waterway_array", {"name": wname, "junction_a": source, "junction_b": dam}
        )
        self.add(
            "demand_array",
            {
                "name": f"{name}_pump_load",
                "bus": str(row["busbar"]),
                "lmax": pmax_pump,
                "fcost": 0.0,
            },
        )
        self.add(
            "pump_array",
            {
                "name": wname,
                "waterway": wname,
                "demand": f"{name}_pump_load",
                "pump_factor": factor,
                "capacity": pmax_pump / factor,
            },
        )
        _ = group

    # ------------------------------------------------------------------
    def penetration(self) -> None:
        """Yearly caps on new PV / wind capacity."""
        if not self.opts.penetration_limits:
            return
        areas = self.pkg.table("ControlArea")
        area = str(areas.iloc[0]["name"]) if len(areas) else "SEN"
        for param, cls in (
            ("max_pv_penetration", "PvGenerator"),
            ("max_wind_penetration", "WindGenerator"),
        ):
            ser = self.get_series(param)
            if ser is None or area not in ser:
                continue
            names = {
                str(r["name"])
                for _, r in self.pkg.table(cls).iterrows()
                if self.is_candidate(r)
            }
            cands = [
                g
                for g in self.sys.get("generator_array", [])
                if g["name"] in names and "expmod" in g
            ]
            for year in self.grid.years:
                stage = self.grid.first_stage_of_year(year)
                cap = float(
                    ser.at(area, self.stage_dates[stage.uid - 1 : stage.uid])[0]
                )
                buildable = [g["name"] for g in cands if g["expmod"][stage.uid - 1] > 0]
                if cap >= UNLIMITED / 2 or not buildable:
                    continue
                terms = " + ".join(f"generator('{n}').expmod" for n in buildable)
                self.add(
                    "user_constraint_array",
                    {
                        "name": f"{param}_{year}",
                        "expression": f"{terms} <= {cap:.10g}, for(stage in {{{stage.uid}}})",
                    },
                )

    # ------------------------------------------------------------------
    def simulation(self) -> dict[str, Any]:
        """Blocks, stages, one scenario."""
        blocks: list[dict[str, Any]] = []
        stages: list[dict[str, Any]] = []
        for stage in self.grid.stages:
            for dur in self.grid.block_durations(stage):
                blocks.append({"uid": len(blocks) + 1, "duration": dur})
            stages.append(
                {
                    "uid": stage.uid,
                    "name": f"{stage.year}-{stage.month:02d}",
                    "first_block": stage.first_block,
                    "count_block": self.nbl,
                    "discount_factor": stage.discount_factor,
                    "chronological": True,
                    "period_hours": 24,
                    "month": MONTH_NAMES[stage.month - 1],
                }
            )
        sim: dict[str, Any] = {
            "annual_discount_rate": 0.0,
            "block_array": blocks,
            "stage_array": stages,
        }
        if self.opts.phases == "year":
            sim["phase_array"] = self.year_phases()
        return {
            **sim,
            "scenario_array": [
                {
                    "uid": 1,
                    "name": str(self.tuple.get("name", "H1")),
                    "probability_factor": 1,
                }
            ],
        }

    def year_phases(self) -> list[dict[str, Any]]:
        """One phase per modeled year, over its consecutive stages.

        Every row the converter writes stays inside one stage (the
        penetration caps carry ``for(stage in {uid})``, the CSP couplings
        and the secondary-reserve rule have no stage domain and repeat in
        every stage, the CO2 zone is a price, not a cap), so no row has
        to cross a phase boundary.
        """
        phases: list[dict[str, Any]] = []
        for idx, stage in enumerate(self.grid.stages):
            if phases and phases[-1]["name"] == str(stage.year):
                phases[-1]["count_stage"] += 1
                continue
            if any(p["name"] == str(stage.year) for p in phases):
                raise ValueError(f"stages of year {stage.year} are not consecutive")
            phases.append(
                {
                    "uid": len(phases) + 1,
                    "name": str(stage.year),
                    "first_stage": idx,
                    "count_stage": 1,
                }
            )
        return phases

    def method_options(self) -> dict[str, Any]:
        """``method`` and, for ``--phases year``, its ``sddp_options``."""
        if self.opts.phases == "none":
            return {"method": "monolithic"}
        return {
            "method": "sddp",
            "sddp_options": {
                "max_iterations": self.opts.sddp_max_iterations,
                "convergence_tol": self.opts.sddp_convergence_tol,
            },
        }

    def build(self) -> ConvertResult:
        """Run the conversion."""
        self._offers = []
        self.buses()
        self.lines()
        self.demands()
        zone = self.emission_zone()
        self.thermals(zone)
        self.renewables("PvGenerator", "PV")
        self.renewables("WindGenerator", "Wind")
        self.csp()
        self.hydro()
        self.batteries()
        self.reserves()
        self.penetration()
        planning = {
            "options": {
                "input_directory": self.opts.name,
                "input_format": "parquet",
                "output_format": "parquet",
                **self.method_options(),
                "model_options": {
                    "use_single_bus": False,
                    "use_kirchhoff": self.opts.network == "kvl",
                    "scale_objective": self.opts.scale_objective,
                    "periodic_storage": True,
                    "line_impedance_units": "pu",
                    "candidate_line_kvl_disjunctive": self.opts.candidate_kvl
                    == "disjunctive",
                },
            },
            "simulation": self.simulation(),
            "system": {"name": self.opts.name, **self.sys},
        }
        return ConvertResult(
            planning=planning,
            tables=self.tables.frames(),
            technology=pd.DataFrame(
                self.tech_rows, columns=["class", "name", "technology", "bus", "net"]
            ),
            warnings=self.warnings,
        )


_ARRAY = {
    "Line": "line_array",
    "Generator": "generator_array",
    "Demand": "demand_array",
}


def convert(pkg: AmebaPackage, opts: ConvertOptions | None = None) -> ConvertResult:
    """Convert an AMEBA package to a gtopt planning."""
    return _Builder(pkg, opts or ConvertOptions()).build()
