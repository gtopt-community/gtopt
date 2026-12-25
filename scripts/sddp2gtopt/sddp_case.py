"""Load a classic PSR **SDDP** ``.dat`` study (monthly blocks, historical series).

This is the medium-term counterpart of :mod:`sddp2gtopt.dat_loader` (which
handles the hourly NCP dispatch dialect).  It is selected when the case
ships a per-block demand file ``deme<NB><sfx>.dat`` and builds a
fully time-indexed intermediate model (:class:`SddpBlockCase`) that
:mod:`sddp2gtopt.sddp_case_writer` turns into a multi-scenario SDDP gtopt
planning (JSON + Parquet).

PSR conventions implemented here (all generic, keyed by the system
suffix read from ``sistem.dat``):

* **Existing vs future.**  Every plant/circuit record carries an
  existing (``0``) / future (``1``) flag.  A future element enters service
  at the date of its first ``MOD:``/dated modification record (the way
  committed projects are scheduled in the COES cases); a future element
  without any modification never operates.
* **Modifications.**  ``mtermi``/``mhidro``/``mgnd``/``mcirc`` records
  override non-blank fields from their date onward.
* **Monthly tables.**  ``A~NO`` × 12-month tables (optionally per block)
  give the time-varying limits: volumes, outflows, irrigation, maintenance,
  generation constraints, reserves, demand and block durations.
* **Hydrology.**  ``hinflw.dat`` holds monthly inflows per gauging station
  (``PV`` column of ``chidro``).  With an empty station topology
  (``htopol.dat`` without upstream links) the station values are the
  plant incremental inflows.  Series ``s`` replays the historical year
  ``hydro_initial_year + s - 1``.
"""

from __future__ import annotations

import copy
import dataclasses
import logging
import re
from contextvars import ContextVar
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, NoReturn

from .sddp_dat_parsers import (
    Date,
    MonthlyFile,
    MonthlyTable,
    SddpCircuit,
    SddpControl,
    find_case_file,
    parse_block_profiles,
    parse_bus_load_factors,
    parse_circuit_mods,
    parse_bus_connections,
    parse_circuits,
    parse_csv_dat,
    parse_dated_fw_file,
    parse_demand_durations,
    parse_dbus,
    parse_dbus_areas,
    parse_fuels,
    parse_fw_file,
    parse_hist_inflows,
    parse_mod_file,
    parse_monthly_file,
    parse_sddp_control,
    parse_sum_circuit_mods,
    parse_sum_circuits,
    parse_stage_profiles,
    span_keys,
    parse_system_suffix,
    infer_kv_from_name,
    parse_volt,
    read_lines,
    to_float,
    to_int,
)

logger = logging.getLogger(__name__)

Grid = list[list[float]]  # [stage][block]

# PSR floors circuit reactances below 0.05 % (see ``sddp.out``,
# "Reactancias de circuitos modificadas").
_MIN_X_PCT = 0.05
# Hours → hm³ for 1 m³/s.
HM3_PER_M3S_H = 0.0036
# PSR SDDP "automatic" penalty (``Penal: -1``, echoed as ``Automatico`` in
# ``sddp.out``): 1.1 × deficit cost [$/MWh] × the sum of the production
# coefficients of the plant and of every plant downstream [MWh/hm³]
# (SDDP Methodology Manual, "Volumen mínimo operativo" / "Clasificación de
# las restricciones": minimum storage → 1.1 × deficit cost).
AUTO_PENALTY_FACTOR = 1.1


@dataclass
class StageInfo:
    """One SDDP stage and its block durations [h].

    ``month`` is the period index used for every PSR table lookup: the
    calendar month (1-12) of a monthly study, the week (1-52) of a weekly
    one (``ETAPA 1``), whose first day is ``start``.
    """

    year: int
    month: int
    durations: list[float]
    start: Date | None = None
    # Stage of a buffer year (``NUMERO DE ANOS ADICIONAL``): a copy of the
    # last study year, kept out of reports.
    buffer: bool = False

    @property
    def date(self) -> Date:
        if self.start is not None:
            return self.start
        return (self.year, self.month, 1)

    @property
    def label(self) -> str:
        tag = BUFFER_SUFFIX if self.buffer else ""
        if self.start is not None:
            return f"{self.year}-w{self.month:02d}{tag}"
        return f"{self.year}-{self.month:02d}{tag}"


# Stage-name suffix of the buffer-year stages (outputs / reports drop the
# stages whose name ends with it).
BUFFER_SUFFIX = "-buffer"


# Weekly PSR studies (``ETAPA 1``) spell the monthly file stems with
# ``se`` (semanal) instead of ``me`` (mensual): ``dese05co`` for
# ``deme05co``, ``combseco`` for ``combmeco`` …
_WEEKLY: ContextVar[bool] = ContextVar("sddp2gtopt_weekly", default=False)
_ME_STEM = re.compile(r"me(?=\d{0,3}[a-z]{0,2}\.dat$)")


def _periods() -> int:
    """Periods per year of the study being loaded (12 or 52)."""
    return 52 if _WEEKLY.get() else 12


def _weekly_names(*names: str) -> tuple[str, ...]:
    """``names`` with their weekly spelling first in a weekly study."""
    if not _WEEKLY.get():
        return names
    alt = tuple(_ME_STEM.sub("se", n, count=1) for n in names)
    return alt + tuple(n for n in names if n not in alt)


def _week_start(year: int, week: int) -> Date:
    """First day ``(year, month, day)`` of PSR week ``week`` (7-day weeks
    from 1 January; week 52 runs to 31 December)."""
    import datetime  # pylint: disable=import-outside-toplevel

    d = datetime.date(year, 1, 1) + datetime.timedelta(days=7 * (week - 1))
    return (d.year, d.month, d.day)


@dataclass
class SddpThermal:
    code: int
    name: str
    bus: int
    pmax: Grid
    pmin: Grid
    gcost: list[float]  # per stage [$/MWh]
    pmin_soft: Grid | None = None  # gmme / rgme ``>`` floors (soft)
    capacity: float = 0.0
    fuel: str = ""
    # Multi-fuel sibling (User Manual §7.1.3): code of the principal plant
    # whose units it shares (None = a principal / single-fuel plant).
    principal: int | None = None


@dataclass
class SddpHydro:
    code: int
    name: str
    station: int
    # PSR ``chidro`` has two downstream codes: ``TAA`` (*turbinamiento aguas
    # abajo*) receives the TURBINED water, ``VAA`` (*vertimiento aguas abajo*)
    # the SPILLED water.  Blank = the water leaves the system (sea).
    downstream: int | None  # TAA (turbined)
    spill_to: int | None  # VAA (spilled)
    active: list[bool]
    pot: list[float]  # installed MW per stage (0 = no generator)
    pmax: Grid
    fp: list[float]  # production factor per stage [MW/(m³/s)]
    qmax: list[float]  # turbine flow limit per stage [m³/s] (0 = none)
    bus: int | None = None
    vmin: float = 0.0
    vmax: float = 0.0
    eini: float = 0.0
    # Per stage: min(VMax, vmxo, vesp) -- the flood-control ceiling ``vesp``
    # is hard (PSR: the reservoir is physically smaller).
    emax: list[float] = field(default_factory=list)
    soft_emin: list[float] = field(default_factory=list)  # per stage (vmin op.)
    soft_emin_cost: float = 0.0  # $/hm³
    # ``vale`` alert volume: a second soft floor on the end-of-stage volume
    # [hm³] per stage, 0 = no row (redundant under the operating minimum).
    alert_emin: list[float] = field(default_factory=list)
    alert_cost: float = 0.0  # $/hm³
    alert_auto: bool = False  # ``Penal: -1``: priced by _apply_alert_volumes
    min_outflow: list[float] = field(default_factory=list)  # m³/s
    min_outflow_cost: float = 0.0  # $/(m³/s·h)
    max_outflow: list[float] = field(default_factory=list)  # m³/s (0 = none)
    # Soft cap on turbined + spilled flow (``mxtome``); 0 = not modelled.
    max_outflow_cost: float = 0.0  # $/(m³/s·h)
    irrigation: list[float] = field(default_factory=list)  # m³/s
    irrigation_cost: float = 0.0  # $/(m³/s·h)
    # ``chidro`` ``QMin``: minimum TURBINED flow per stage [m³/s] (PSR "caudal
    # turbinable mínimo"; the total outflow minimum is ``Min.V+T``/mntome).
    min_turbine: list[float] = field(default_factory=list)
    min_turbine_cost: float = 0.0  # $/(m³/s·h)
    pmin_soft: Grid | None = None  # rgme ``>`` floors
    # Variable O&M cost per stage [$/MWh] (``Cos.O&M``, mhidro mods).
    om_cost: list[float] = field(default_factory=list)
    # Filtration vs volume curve (``Filt1..5`` [m³/s] at ``Vol1..5`` [hm³])
    # and the plant that receives it (``.faa``; None = leaves the system).
    seepage: list[tuple[float, float]] = field(default_factory=list)
    seepage_to: int | None = None
    # Inflow stations of out-of-service upstream plants routed here (only
    # when this plant's own station carries no flow in ``hinflw``).
    extra_stations: list[int] = field(default_factory=list)

    @property
    def has_storage(self) -> bool:
        return self.vmax > self.vmin + 1e-9


@dataclass
class SddpRiskCurve:
    """PSR risk-aversion curve (CAR, ``cari*.dat``) of the study system.

    ``car[t]`` is the minimum stored energy at the end of stage ``t`` as a
    fraction of the system's maximum storable energy (0 = no row);
    ``penalty`` prices the shortfall [$/MWh].
    """

    name: str
    car: list[float]
    penalty: float


@dataclass
class SddpRenewable:
    code: int
    name: str
    bus: int
    station: str  # profile column (gndsite name)
    tech: int  # PSR TechTyp: 0 other, 1 wind, 2 solar, 3 biomass, 4 small hydro, 5 CSP
    capacity: list[float]  # MW per stage (0 = inactive)
    om_cost: float = 0.0


@dataclass
class SddpBattery:
    code: int
    name: str
    bus: int
    emin: float
    emax: float
    eini: float
    pmax: float
    eff_charge: float
    eff_discharge: float


@dataclass
class SddpLine:
    code: int
    name: str
    from_bus: int
    to_bus: int
    voltage: float
    resistance: float  # Ω
    reactance: float  # Ω
    active: list[bool]
    tmax: list[float]  # MW per stage


@dataclass
class SddpSumLimit:
    """A ``csumcirc`` transmission cut on modelled lines (per stage bounds)."""

    code: int
    name: str
    terms: list[tuple[float, int]]  # (coefficient, SddpLine.code)
    lb: list[float]  # per stage [MW]; <= -9999 = no lower bound
    ub: list[float]  # per stage [MW]; >= 9999 = no upper bound


@dataclass
class SddpBlockCase:
    """Fully time-indexed PSR SDDP study (input to the gtopt writer)."""

    control: SddpControl
    suffix: str
    stages: list[StageInfo]
    scenarios: list[int]  # series numbers (1-based)
    hydro_years: list[int]  # first hydrology year of each scenario
    buses: dict[int, str]
    bus_kv: dict[int, float]
    lines: list[SddpLine]
    thermals: list[SddpThermal]
    hydros: list[SddpHydro]
    renewables: list[SddpRenewable]
    batteries: list[SddpBattery]
    demands: dict[int, Grid]  # bus → [stage][block] MW
    inflows: dict[int, list[list[float]]]  # station → [scenario][stage] m³/s
    profiles: dict[str, list[Grid]]  # station → [scenario][stage][block] p.u.
    skipped: list[str] = field(default_factory=list)
    sum_limits: list[SddpSumLimit] = field(default_factory=list)
    # Plants never in service in the horizon (not modelled): NUM → the plant
    # their water continues to (``VAA``, else ``TAA``), so cascades through
    # them are not cut.
    hydro_bypass: dict[int, int | None] = field(default_factory=dict)
    # Trailing buffer-year stages (``NUMERO DE ANOS ADICIONAL``).
    buffer_stages: int = 0
    # Risk-aversion curve (``AVRS`` != 0 and a ``cari*.dat`` file).
    risk_curve: SddpRiskCurve | None = None

    @property
    def num_blocks(self) -> int:
        return len(self.stages[0].durations) if self.stages else 0


# ───────────────────────────── generic helpers ──────────────────────────────


def is_sddp_block_case(case_dir: str | Path) -> bool:
    """True when ``case_dir`` is a PSR SDDP block study (has ``deme*.dat``)."""
    case_dir = Path(case_dir)
    if not case_dir.is_dir():
        return False
    has_demand = any(case_dir.glob("deme*.dat*")) or any(case_dir.glob("dese*.dat*"))
    return has_demand and any(case_dir.glob("[sS]ddp.dat*"))


def _stage_dates(ctl: SddpControl) -> list[tuple[int, int]]:
    """``(year, period)`` of every stage; period = month, or week when
    ``ETAPA 1`` (52 weeks per year)."""
    per = 52 if ctl.stage_type == 1 else 12
    out = []
    y, m = ctl.initial_year, max(1, ctl.initial_stage)
    for _ in range(ctl.num_stages):
        out.append((y, m))
        m += 1
        if m > per:
            m, y = 1, y + 1
    return out


def _effective(
    base: dict[str, str],
    mods: list[tuple[Date, dict[str, str]]],
    when: Date,
) -> dict[str, str]:
    """Base record overridden by every modification dated ``<= when``."""
    rec = dict(base)
    for date, mod in mods:
        if date <= when:
            for k, v in mod.items():
                if v != "":
                    rec[k] = v
    return rec


def _entry_date(
    is_future: bool, mods: list[tuple[Date, dict[str, str]]]
) -> Date | None:
    """Service-entry date: ``(0,0,0)`` for existing, first mod for future."""
    if not is_future:
        return (0, 0, 0)
    dates = sorted(d for d, _ in mods)
    return dates[0] if dates else None


def _group_mods(
    mods: list[tuple[Date, dict[str, str]]], key: str
) -> dict[int, list[tuple[Date, dict[str, str]]]]:
    out: dict[int, list[tuple[Date, dict[str, str]]]] = {}
    for date, rec in sorted(mods, key=lambda x: x[0]):
        code = to_int(rec.get(key))
        if code is not None:
            out.setdefault(code, []).append((date, rec))
    return out


def _fv(rec: dict[str, str], key: str, default: float = 0.0) -> float:
    v = to_float(rec.get(key))
    return default if v is None else v


def _tagged(stem: str, nb_tag: str, sfx: str = "") -> tuple[str, ...]:
    """Block-tagged file names: 3-digit then 2-digit block count.

    ``deme05pe``/``dbf005pe``/``duvame09``/``rgme09gu`` … — several block
    resolutions may coexist in a case (``deme03``/``deme05``/``deme09``),
    so no wildcard fallback is used.
    """
    return _weekly_names(f"{stem}{nb_tag}{sfx}.dat", f"{stem}{nb_tag[-2:]}{sfx}.dat")


def _table_value(
    table: MonthlyTable | None, year: int, month: int, block: int = 0
) -> float | None:
    """Monthly-table lookup, falling back to the latest earlier year."""
    if table is None:
        return None
    v = table.get(year, month, block)
    if v is not None:
        return v
    years = sorted(y for (y, b) in table.values if b == block and y < year)
    for y in reversed(years):
        v = table.get(y, month, block)
        if v is not None:
            return v
    return None


def _availability(
    mf: MonthlyFile | None,
    code: int,
    year: int,
    month: int,
    installed: float,
    units: int,
    *,
    icp: float = 0.0,
    ih: float = 0.0,
    use_schedule: bool = True,
) -> float:
    """Available fraction (0–1) of a plant: maintenance + outage rates.

    PSR User Manual §5.1.3 k–l / §5.3 (hydro) and §7.1.1 d–e (thermal):
    in a period the ``pm*`` maintenance schedule covers (and ``USA CRON.
    MANTENIMIENTO = 1``) the capacity is the schedule's availability times
    ``1 - ICP``; in any other period it is ``1 - IH`` alone ("la duración
    de los datos de mantenimiento puede ser inferior a la del período de
    estudio ... usará IH", §5.3).  ICP and IH are never applied together,
    and a period without schedule data never borrows another year's.

    The coverage is per period, not per calendar year: operators export a
    rolling 12-month / 52-week window (XM: 2016-w22 … 2017-w21; UPME:
    2015-03 … 2016-03), so the blank periods around it are "not known"
    (IH), not "no maintenance".
    """
    t = mf.by_code().get(code) if mf is not None and use_schedule else None
    v = t.get(year, month) if t is not None else None
    if mf is None or t is None or v is None:
        return max(0.0, 1.0 - ih / 100.0)
    forced = max(0.0, 1.0 - icp / 100.0)
    if installed <= 0:
        return forced
    kind = (t.units if t.units else None) or mf.units or 2
    info = (t.info_type if t.info_type else None) or mf.info_type
    if info == 1:  # reduction
        if kind == 2:
            return forced * max(0.0, 1.0 - v / 100.0)
        if kind == 3:
            return forced * max(0.0, 1.0 - v / installed)
        if kind == 1 and units > 0:
            return forced * max(0.0, 1.0 - v / units)
        return forced
    if kind == 2:
        return forced * max(0.0, min(1.0, v / 100.0))
    if kind == 3:
        return forced * max(0.0, min(1.0, v / installed))
    if kind == 1 and units > 0:
        return forced * max(0.0, min(1.0, v / units))
    return forced


def _sys_file(case_dir: Path, stem: str, sfx: str) -> Path | None:
    """``<stem><sfx>.dat`` of the study system.

    The ``<stem>*.dat`` wildcard is used only when the case has no system
    suffix: a multi-system case (``sistem.dat`` lists ``co``/``ec``/``pa``
    …) that lacks the study system's file must not pick another
    system's (``cgndec.dat`` for a Colombia-only study).
    """
    if sfx:
        return find_case_file(case_dir, f"{stem}{sfx}.dat")
    return find_case_file(case_dir, f"{stem}.dat", f"{stem}*.dat")


def _opt_monthly(case_dir: Path, *names: str) -> MonthlyFile | None:
    path = find_case_file(case_dir, *_weekly_names(*names))
    return parse_monthly_file(path) if path is not None else None


def _resolve_additional_years(value: str | int, ctl: SddpControl) -> int:
    """Buffer years: ``"auto"`` = ``sddp.dat``, else an integer >= 0."""
    if value == "auto":
        return max(0, ctl.additional_years)
    try:
        n = int(value)
    except (TypeError, ValueError):
        n = -1
    if n < 0:
        raise ValueError(
            f"additional_years must be auto or an integer >= 0, not {value!r}"
        )
    return n


def _append_buffer_years(  # noqa: PLR0913  # pylint: disable=too-many-arguments
    years: int,
    stages: list[StageInfo],
    components: dict[str, list[Any]],
    demands: dict[int, Grid],
    profiles: dict[str, list[Grid]],
    skipped: list[str],
) -> int:
    """Append ``years`` buffer years that repeat the last study year.

    PSR SDDP extends the horizon by ``NUMERO DE ANOS ADICIONAL`` years so
    that the stored water keeps a value at the end of the study (without
    them the last stages see it as worthless and empty the reservoirs).
    Each buffer stage is a copy of the stage one year (12 months or 52
    weeks) earlier in the last study year: block durations, demand, every
    per-stage plant and line value (availability, costs, limits, rules)
    and the renewable profiles.  A study
    shorter than a year repeats its whole horizon.  The calendar advances
    (``year + k``) and the stages are flagged :attr:`StageInfo.buffer`
    (name suffix :data:`BUFFER_SUFFIX`).  Discounting is unchanged: the
    buffer stages continue at the study's ``TASA DE DESCUENTO``.

    The inflows are not copied: the caller loads them over the extended
    stage list, so each forward series runs on into the next historical
    years through the buffer, as PSR's forward series do (a copy of the
    last study year would end every scenario with the same hydrological
    year twice).

    Returns the number of buffer stages added.
    """
    n = len(stages)
    if years <= 0 or n == 0:
        return 0
    window = min(_periods(), n)
    src = [n - window + (k % window) for k in range(years * window)]
    for k, i in enumerate(src):
        st = stages[i]
        yr = st.year + 1 + k // window
        stages.append(
            StageInfo(
                year=yr,
                month=st.month,
                durations=list(st.durations),
                start=_week_start(yr, st.month) if st.start is not None else None,
                buffer=True,
            )
        )

    def ext(seq: list[Any]) -> list[Any]:
        if len(seq) != n:
            return seq
        return seq + [copy.deepcopy(seq[i]) for i in src]

    for items in components.values():
        for obj in items:
            for f in dataclasses.fields(obj):
                v = getattr(obj, f.name)
                if isinstance(v, list) and len(v) == n and f.name not in _NOT_PER_STAGE:
                    setattr(obj, f.name, ext(v))
    for bus, grid in demands.items():
        demands[bus] = ext(grid)
    for name, per_scn_p in profiles.items():
        profiles[name] = [ext(g) for g in per_scn_p]
    added = len(src)
    skipped.append(
        f"buffer: {years} additional year(s) (NUMERO DE ANOS ADICIONAL) = "
        f"stages {n + 1}-{n + added} ({BUFFER_SUFFIX!r} names), a repeat of "
        f"stages {n - window + 1}-{n} (durations, demand, plant/line data, "
        "profiles; the inflow series continue); exclude them from reports"
    )
    return added


# Dataclass list fields that are NOT indexed by stage (never extended).
_NOT_PER_STAGE = frozenset({"extra_stations", "terms"})


# ──────────────────────────────── loaders ───────────────────────────────────


def _load_stages(
    case_dir: Path, ctl: SddpControl, nb_tag: str, sfx: str = ""
) -> list[StageInfo]:
    """Stage list with block durations.

    Sources, first hit wins: ``duvame`` hours, ``durfix`` %, the
    ``DURAT(%)`` header of the ``deme`` demand file (legacy SDDP), and
    last equal blocks.
    """
    duva = _opt_monthly(case_dir, *_tagged("duvame", nb_tag))
    dur_tab = duva.tables[0] if duva and duva.tables else None
    fix_path = find_case_file(case_dir, *_tagged("durfix", nb_tag))
    fix_pct: list[float] = []
    if fix_path is not None:
        from .sddp_dat_parsers import (  # pylint: disable=import-outside-toplevel
            parse_fixed_durations,
        )

        fix_pct = parse_fixed_durations(fix_path)
    if not fix_pct:
        deme_path = find_case_file(case_dir, *_tagged("deme", nb_tag, sfx))
        if deme_path is not None:
            pct = parse_demand_durations(deme_path)
            if len(pct) == ctl.num_blocks:
                fix_pct = pct
    stages: list[StageInfo] = []
    import calendar  # pylint: disable=import-outside-toplevel

    weekly = ctl.stage_type == 1
    for y, m in _stage_dates(ctl):
        # Weekly studies: 168-h weeks (the 1-2 extra days of PSR week 52
        # are not modelled).
        hours = 168.0 if weekly else calendar.monthrange(y, m)[1] * 24.0
        durs: list[float] = []
        for b in range(1, ctl.num_blocks + 1):
            v = _table_value(dur_tab, y, m, b)
            if v is None and fix_pct:
                v = hours * fix_pct[b - 1] / 100.0
            if v is None:
                v = hours / ctl.num_blocks
            durs.append(v)
        stages.append(
            StageInfo(
                year=y,
                month=m,
                durations=durs,
                start=_week_start(y, m) if weekly else None,
            )
        )
    return stages


def _load_demands(
    case_dir: Path,
    sfx: str,
    nb_tag: str,
    stages: list[StageInfo],
    skipped: list[str] | None = None,
    bus_load_factors: str = "cumulative",
) -> dict[int, Grid]:
    """Per-bus MW demand: ``deme`` class energy × normalised ``dbf`` factors.

    ``bus_load_factors="cumulative"`` (default) reads the dated ``dbf``
    records as per-bus modifications: the factors in force at a stage are
    every bus's latest record dated on or before it, so a dated block that
    lists only the buses that change (UPME ``dbf005co``: 286 buses at
    01/01/1970, then 1-2 buses per later date) keeps the others.
    ``"snapshot"`` (former behaviour) uses only the latest dated block.

    A case without ``deme`` has no demand (recorded in ``skipped`` and
    logged); a ``deme`` without its ``dbf`` bus factors is an error, and
    a load class with no ``dbf`` rows is recorded with its lost energy
    -- all three used to give zero demand silently.
    """
    note = skipped if skipped is not None else []
    deme_names = _tagged("deme", nb_tag, sfx)
    deme = _opt_monthly(case_dir, *deme_names)
    if deme is None:
        msg = f"no demand file ({' / '.join(deme_names)}): the case has NO demand"
        logger.warning("%s in %s", msg, case_dir)
        note.append(msg)
        return {}
    dbf_names = _tagged("dbf", nb_tag, sfx)
    dbf_path = find_case_file(case_dir, *dbf_names)
    if dbf_path is None:
        raise FileNotFoundError(
            f"{case_dir}: demand file {' / '.join(deme_names)} found but not "
            f"its bus load factors {' / '.join(dbf_names)}; without them the "
            "demand cannot be placed on buses"
        )
    factors = parse_bus_load_factors(dbf_path)
    nb = len(stages[0].durations) if stages else 0
    out: dict[int, Grid] = {}
    dates_by_class: dict[int, list[Date]] = {}
    for lcod, date in factors:
        dates_by_class.setdefault(lcod, []).append(date)
    for v in dates_by_class.values():
        v.sort()
    for t in deme.tables:
        dates = dates_by_class.get(t.code, [])
        if not dates:
            lost = sum(
                _table_value(t, st.year, st.month, b + 1) or 0.0
                for st in stages
                for b in range(nb)
            )
            msg = (
                f"demand class {t.code} ({t.name}) has no rows in "
                f"{dbf_path.name}: its {lost:.1f} GWh are dropped"
            )
            logger.warning("%s", msg)
            note.append(msg)
            continue
        for s, st in enumerate(stages):
            fdate = next((d for d in reversed(dates) if d <= st.date), None)
            if fdate is None and dates:
                fdate = dates[0]
            for b in range(nb):
                gwh = _table_value(t, st.year, st.month, b + 1) or 0.0
                mw = gwh * 1000.0 / st.durations[b] if st.durations[b] > 0 else 0.0
                if bus_load_factors == "snapshot":
                    weights = (
                        factors.get((t.code, fdate), {}).get(b + 1, {}) if fdate else {}
                    )
                else:
                    weights = {}
                    for d in dates:
                        if fdate is None or d > fdate:
                            break
                        weights.update(factors.get((t.code, d), {}).get(b + 1, {}))
                tot = sum(weights.values())
                if tot <= 0:
                    continue
                for bus, w in weights.items():
                    if w == 0:
                        continue
                    grid = out.setdefault(bus, [[0.0] * nb for _ in stages])
                    grid[s][b] += mw * w / tot
    return out


# PSR marks an open (switched-out) circuit in ``mcirc`` with the
# ``99999.99999`` R/X sentinel (and a 1 MW rating).
_OPEN_X_PCT = 9999.0


def _is_open(c: SddpCircuit) -> bool:
    return abs(c.x_pct) >= _OPEN_X_PCT


def _load_network(
    case_dir: Path,
    stages: list[StageInfo],
    skipped: list[str],
    *,
    open_circuits: bool = True,
) -> tuple[
    dict[int, str], dict[int, float], dict[tuple[int, int], int], list[SddpLine]
]:
    bus_path = find_case_file(case_dir, "dbus.dat")
    if bus_path is None:
        return {}, {}, {}, []
    buses, gen_bus = parse_dbus(bus_path)
    conn_path = find_case_file(case_dir, "busconnection.dat")
    if conn_path is not None:
        gen_bus.update(parse_bus_connections(conn_path))
    volt_path = find_case_file(case_dir, "volt.dat", "Volt.dat")
    kv = parse_volt(volt_path) if volt_path else {}
    # ``volt.dat`` may leave buses at 0 kV (every AMM Guatemala bus);
    # recover the level from the name (``ESC-231`` → 230).  The line
    # impedances are built from X % on the 100 MVA base with
    # ``Z_base = V²/100``, so ``X/V²`` — what the LP uses — does not
    # depend on the voltage: this only fixes the reported kV.
    for num, name in buses.items():
        if num not in kv:
            named = infer_kv_from_name(name)
            if named is not None:
                kv[num] = named
    lines: list[SddpLine] = []
    circ_path = find_case_file(case_dir, "dcirc.dat")
    if circ_path is None:
        return buses, kv, gen_bus, lines
    base = parse_circuits(circ_path)
    mcirc_path = find_case_file(case_dir, "mcirc.dat")
    mods: dict[int, list[tuple[Date, SddpCircuit]]] = {}
    if mcirc_path is not None:
        for date, c in parse_circuit_mods(mcirc_path):
            mods.setdefault(c.code, []).append((date, c))
    n_open = 0
    for c in base:
        cmods = sorted(mods.get(c.code, []), key=lambda x: x[0])
        entry = (0, 0, 0) if not c.future else (cmods[0][0] if cmods else None)
        active: list[bool] = []
        tmax: list[float] = []
        rec = c
        opened = False
        for st in stages:
            eff = c
            for d, m in cmods:
                if d <= st.date:
                    eff = m
            rec = eff
            on = entry is not None and entry <= st.date
            if on and open_circuits and _is_open(eff):
                on = False
                opened = True
            active.append(on)
            tmax.append(eff.rating)
        if not any(active):
            n_open += opened
            continue
        n_open += opened
        first = next(i for i, a in enumerate(active) if a)
        eff = c
        for d, m in cmods:
            if d <= stages[first].date:
                eff = m
        if eff.from_bus not in buses or eff.to_bus not in buses:
            continue
        volt = max(kv.get(eff.from_bus, 0.0), kv.get(eff.to_bus, 0.0)) or 100.0
        zbase = volt * volt / 100.0
        x_pct = eff.x_pct if abs(eff.x_pct) >= _MIN_X_PCT else _MIN_X_PCT
        lines.append(
            SddpLine(
                code=c.code,
                name=(rec.name or f"c{c.code}").replace(" ", "_"),
                from_bus=eff.from_bus,
                to_bus=eff.to_bus,
                voltage=volt,
                resistance=max(0.0, eff.r_pct) / 100.0 * zbase,
                reactance=x_pct / 100.0 * zbase,
                active=active,
                tmax=tmax,
            )
        )
    if n_open:
        skipped.append(
            f"network: {n_open} circuit(s) opened by mcirc (X = 99999 sentinel) "
            "are inactive while open (open_circuits)"
        )
    elif not open_circuits and any(_is_open(m) for ms in mods.values() for _, m in ms):
        skipped.append(
            "network: mcirc open-circuit records (X = 99999) kept as lines with "
            "the base reactance (open_circuits off, former behaviour)"
        )
    return buses, kv, gen_bus, lines


def _load_sum_limits(
    case_dir: Path,
    stages: list[StageInfo],
    lines: list[SddpLine],
    skipped: list[str],
) -> list[SddpSumLimit]:
    """``csumcirc`` + ``msumcirc*`` → transmission cuts on modelled lines.

    Circuits are matched by their ``dcirc`` name; a term naming no
    modelled line (unknown or never in service) is dropped and reported.
    ``msumcirc`` records change ``LB``/``UB`` from their date onward.
    """
    path = find_case_file(case_dir, "csumcirc.dat")
    if path is None:
        return []
    recs = parse_sum_circuits(path)
    mods: dict[int, list[tuple[Date, str, float]]] = {}
    for mpath in sorted(case_dir.glob("msumcirc*.dat*")):
        for date, code, key, val in parse_sum_circuit_mods(mpath):
            mods.setdefault(code, []).append((date, key, val))
    by_name: dict[str, list[SddpLine]] = {}
    for ln in lines:
        by_name.setdefault(ln.name, []).append(ln)
    out: list[SddpSumLimit] = []
    missing: list[str] = []
    for rec in recs:
        terms: list[tuple[float, int]] = []
        for coef, cname in rec.terms:
            hits = by_name.get(cname.replace(" ", "_"), [])
            if not hits:
                missing.append(f"{rec.name}:{cname}")
            terms.extend((coef, ln.code) for ln in hits)
        if not terms:
            continue
        lb, ub = [], []
        cmods = sorted(mods.get(rec.code, []), key=lambda m: m[0])
        for st in stages:
            lo, hi = rec.lb, rec.ub
            for date, key, val in cmods:
                if date <= st.date:
                    if key == "LB":
                        lo = val
                    else:
                        hi = val
            lb.append(lo)
            ub.append(hi)
        out.append(SddpSumLimit(rec.code, rec.name, terms, lb, ub))
    if missing:
        skipped.append(
            f"csumcirc: {len(missing)} term(s) name no modelled circuit, "
            f"dropped: {', '.join(missing)}"
        )
    return out


def _reserve_derate(rrme: MonthlyFile | None) -> dict[tuple[str, int], MonthlyTable]:
    if rrme is None:
        return {}
    return {(t.tag or "?", t.code): t for t in rrme.tables}


def _gen_constraints(
    rgme: MonthlyFile | None,
) -> dict[tuple[str, int], list[MonthlyTable]]:
    out: dict[tuple[str, int], list[MonthlyTable]] = {}
    if rgme is None:
        return out
    for t in rgme.tables:
        if t.target is not None:
            out.setdefault(t.target, []).append(t)
    return out


def _load_thermals(
    case_dir: Path,
    sfx: str,
    nb_tag: str,
    stages: list[StageInfo],
    gen_bus: dict[tuple[int, int], int],
    skipped: list[str],
    *,
    use_schedule: bool = True,
) -> list[SddpThermal]:
    path = _sys_file(case_dir, "ctermi", sfx)
    if path is None:
        return []
    fuel_path = _sys_file(case_dir, "ccombu", sfx)
    fuels = parse_fuels(fuel_path) if fuel_path else {}
    # Monthly fuel-price schedule (``combme``) overrides ``ccombu`` costs.
    fuel_prices = _monthly_by_code(_opt_monthly(case_dir, f"combme{sfx}.dat"))
    _, recs = parse_fw_file(path, key_label="Nombre")
    mod_path = find_case_file(case_dir, f"mtermi{sfx}.dat")
    mods = _group_mods(parse_mod_file(mod_path), "Num") if mod_path else {}
    pmtr = _opt_monthly(case_dir, f"pmtrme{sfx}.dat")
    gmin = _opt_monthly(case_dir, *_tagged("gmme", nb_tag, sfx))
    gmin_by = gmin.by_code() if gmin else {}
    rrme = _reserve_derate(_opt_monthly(case_dir, *_tagged("rrme", nb_tag, sfx)))
    rgme = _gen_constraints(_opt_monthly(case_dir, *_tagged("rgme", nb_tag, sfx)))
    nb = len(stages[0].durations)
    by_code = {c: r for r in recs if (c := to_int(r.get("Num"))) is not None}
    principal_of = _multi_fuel_siblings(recs)
    out: list[SddpThermal] = []
    for base in recs:
        code = to_int(base.get("Num"))
        if code is None:
            continue
        bus = gen_bus.get((2, code))
        pmods = mods.get(code, [])
        entry = _entry_date(base.get("Tipo", "0") == "1", pmods)
        # A sibling is one more fuel of the principal's units: it exists
        # only while the principal does and shares its GerMin, ICP/IH, MR
        # and maintenance schedule (User Manual §7.1.3, §7.2).
        prin = principal_of.get(code)
        prin_base = by_code.get(prin) if prin is not None else None
        prin_mods = mods.get(prin, []) if prin is not None else []
        if prin_base is not None:
            prin_entry = _entry_date(prin_base.get("Tipo", "0") == "1", prin_mods)
            entry = max(entry, prin_entry) if entry and prin_entry else None
        if bus is None or entry is None:
            continue
        pmax: Grid = []
        pmin: Grid = []
        soft: Grid = []
        gcost: list[float] = []
        any_soft = False
        cap = 0.0
        for st in stages:
            rec = _effective(base, pmods, st.date)
            on = entry <= st.date
            gmax = _fv(rec, "GerMax", _fv(rec, "PotIns"))
            # The maintenance schedule (MW / units) is the principal's.
            sched_mw = gmax
            if prin_base is not None:
                shared = _effective(prin_base, prin_mods, st.date)
                rec.update({k: shared.get(k, "") for k in _SIBLING_SHARED})
                sched_mw = _fv(shared, "GerMax", _fv(shared, "PotIns"))
            # A GerMax modification above PotIns raises the plant: the
            # capacity must cover every stage's pmax.
            cap = max(cap, _fv(rec, "PotIns"), gmax)
            nuni = int(_fv(rec, "#Uni", 1.0))
            # Teif is the thermal ICP (User Manual §7.1.1 d).
            avail = _availability(
                pmtr,
                prin if prin is not None else code,
                st.year,
                st.month,
                sched_mw,
                nuni,
                icp=_fv(rec, "Teif"),
                ih=_fv(rec, "Ih"),
                use_schedule=use_schedule,
            )
            avail_mw = gmax * avail if on else 0.0
            fcode = int(_fv(rec, "Comb"))
            fuel_cost = fuels.get(fcode, 0.0)
            fp = _table_value(fuel_prices.get(fcode), st.year, st.month)
            if fp is not None and fp > 0:
                fuel_cost = fp
            cesp = _fv(rec, "CEsp1")
            gcost.append(cesp * fuel_cost + _fv(rec, "CVaria"))
            must = rec.get("MR", "0") == "1"
            row_max: list[float] = []
            row_min: list[float] = []
            row_soft: list[float] = []
            for b in range(1, nb + 1):
                hi = avail_mw
                res = rrme.get(("t", code))
                rv = _table_value(res, st.year, st.month, b)
                if rv:
                    hi *= max(0.0, 1.0 - rv / 100.0)
                lo = min(_fv(rec, "GerMin") * avail, hi) if must and on else 0.0
                floor = 0.0
                gm = gmin_by.get(code)
                gv = _table_value(gm, st.year, st.month, b)
                if gv and on:
                    floor = max(floor, gv)
                for t in rgme.get(("T", code), []):
                    v = _table_value(t, st.year, st.month, b)
                    if v is None or not on:
                        continue
                    if t.sense == "<":
                        hi = min(hi, v)
                    elif t.sense in (">", "="):
                        floor = max(floor, v)
                        if t.sense == "=":
                            hi = min(hi, max(v, 0.0)) if v > 0 else hi
                floor = min(floor, hi)
                any_soft = any_soft or floor > 0
                row_max.append(hi)
                row_min.append(min(lo, hi))
                row_soft.append(floor)
            pmax.append(row_max)
            pmin.append(row_min)
            soft.append(row_soft)
        if all(v <= 0 for row in pmax for v in row):
            continue
        out.append(
            SddpThermal(
                code=code,
                name=base.get("Nombre", f"t{code}"),
                bus=bus,
                pmax=pmax,
                pmin=pmin,
                gcost=gcost,
                pmin_soft=soft if any_soft else None,
                capacity=cap,
                principal=prin,
            )
        )
    if mods:
        logger.info("thermal modifications: %d plant(s)", len(mods))
    kept = {t.code for t in out}
    pairs = sorted(
        f"{by_code[p].get('Nombre', p)}+{by_code[c].get('Nombre', c)}"
        for c, p in principal_of.items()
        if c in kept and p in kept
    )
    if pairs:
        skipped.append(
            f"thermal: {len(pairs)} multi-fuel sibling(s) share their "
            "principal's units (GerMin, ICP/IH, MR, maintenance) and one "
            "joint per-stage limit sum(g_k / pmax_k) <= 1 "
            f"(user_constraint fuel_*): {', '.join(pairs)}"
        )
    skipped.append(
        "thermal unit commitment / ramps / min up-down (opectr) relaxed: "
        "monthly blocks are non-chronological; GerMin enforced only for MR=1"
    )
    return out


# Fields a multi-fuel sibling takes from its principal (User Manual §7.1.3:
# "Generación Mínima, IH (%), ICP (%) son iguales al de la planta térmica
# principal"; the units, and with them must-run, are the same).
_SIBLING_SHARED = ("#Uni", "GerMin", "Teif", "Ih", "MR")


def _multi_fuel_siblings(recs: list[dict[str, str]]) -> dict[int, int]:
    """``{sibling code: principal code}`` from ``NAdF`` and fields ``1..3``.

    A ``ctermi`` record with ``NAdF = k`` > 0 lists the codes of its ``k``
    alternative-fuel siblings in the fields after it (User Manual §7.1.1 f,
    §7.1.3: a bi/tri-fuel plant is two/three plants with the same units).
    """
    out: dict[int, int] = {}
    for rec in recs:
        code = to_int(rec.get("Num"))
        k = to_int(rec.get("NAdF")) or 0
        if code is None or k <= 0:
            continue
        for i in range(1, k + 1):
            sib = to_int(rec.get(str(i)))
            if sib is not None and sib != code:
                out.setdefault(sib, code)
    return out


def _monthly_by_code(mf: MonthlyFile | None) -> dict[int, MonthlyTable]:
    return mf.by_code() if mf else {}


def _load_hydros(
    case_dir: Path,
    sfx: str,
    nb_tag: str,
    stages: list[StageInfo],
    gen_bus: dict[tuple[int, int], int],
    ctl: SddpControl,
    skipped: list[str],
    bypass: dict[int, int | None] | None = None,
    *,
    legacy_auto_penalty: bool = False,
    model_max_outflow: bool = True,
) -> list[SddpHydro]:
    path = _sys_file(case_dir, "chidro", sfx)
    if path is None:
        return []
    spans, recs = parse_fw_file(path, key_label="Nombre")
    keys = span_keys(spans)
    cota_vol = [
        (keys[i], keys[i + 1])
        for i, k in enumerate(keys[:-1])
        if re.fullmatch(r"Cota\d", k)
    ]
    mod_path = find_case_file(case_dir, f"mhidro{sfx}.dat")
    mods = _group_mods(parse_mod_file(mod_path), "NUM") if mod_path else {}
    pmhi = _opt_monthly(case_dir, f"pmhime{sfx}.dat")
    vmin_t = _monthly_by_code(_opt_monthly(case_dir, f"vminme{sfx}.dat"))
    vmxo_t = _monthly_by_code(_opt_monthly(case_dir, f"vmxome{sfx}.dat"))
    # Flood-control ceiling (volumen de espera) and alert volume.
    vesp_t = _monthly_by_code(
        _opt_monthly(case_dir, f"vespme{sfx}.dat", f"vesp{sfx}.dat")
    )
    vale_t = _monthly_by_code(
        _opt_monthly(case_dir, f"valeme{sfx}.dat", f"vale{sfx}.dat")
    )
    mnto_t = _monthly_by_code(_opt_monthly(case_dir, f"mntome{sfx}.dat"))
    mxto_t = _monthly_by_code(_opt_monthly(case_dir, f"mxtome{sfx}.dat"))
    mxtb_t = _monthly_by_code(_opt_monthly(case_dir, f"mxtbme{sfx}.dat"))
    rieg_t = _monthly_by_code(_opt_monthly(case_dir, f"riegme{sfx}.dat"))
    rrme = _reserve_derate(_opt_monthly(case_dir, *_tagged("rrme", nb_tag, sfx)))
    rgme = _gen_constraints(_opt_monthly(case_dir, *_tagged("rgme", nb_tag, sfx)))
    nb = len(stages[0].durations)
    pen_hm3 = 1000.0  # k$/hm³ → $/hm³
    out: list[SddpHydro] = []
    dropped: dict[int, tuple[int, int | None]] = {}
    dropped_names: dict[int, str] = {}
    # Rows whose penalty is PSR "automatic" (``-1`` or absent): filled in by
    # ``_apply_auto_penalties`` once the whole cascade is known.
    auto_rows: list[tuple[SddpHydro, str]] = []
    for base in recs:
        code = to_int(base.get("NUM"))
        if code is None:
            continue
        hmods = mods.get(code, [])
        entry = _entry_date(base.get("Tipo", "0") == "1", hmods)
        active = [entry is not None and entry <= st.date for st in stages]
        if not any(active):
            # Not built in the horizon: no turbine, so water reaching it
            # follows the spill path (VAA), else the turbine path (TAA).
            dropped_names[code] = base.get("Nombre", f"h{code}")
            dropped[code] = (
                to_int(base.get("PV")) or 0,
                to_int(base.get("VAA")) or to_int(base.get("TAA")) or None,
            )
            if bypass is not None:
                bypass[code] = dropped[code][1]
            continue
        first = active.index(True)
        rec0 = _effective(base, hmods, stages[first].date)
        vmin = _fv(rec0, "VMin")
        vmax = _fv(rec0, "VMax")
        eini = _initial_volume(rec0, vmin, vmax, cota_vol)
        pot: list[float] = []
        pmax: Grid = []
        fp: list[float] = []
        om: list[float] = []
        qmax: list[float] = []
        emax: list[float] = []
        soft_emin: list[float] = []
        alert: list[float] = []
        min_out: list[float] = []
        max_out: list[float] = []
        irrig: list[float] = []
        qmin: list[float] = []
        soft: Grid = []
        any_soft = False
        for s, st in enumerate(stages):
            rec = _effective(base, hmods, st.date)
            on = active[s]
            p_inst = _fv(rec, "Pot") if on else 0.0
            nuni = int(_fv(rec, "#Uni", 1.0))
            avail = _availability(
                pmhi,
                code,
                st.year,
                st.month,
                p_inst,
                nuni,
                icp=_fv(rec, "ICP"),
                ih=_fv(rec, "IH"),
                use_schedule=ctl.use_maintenance_schedule,
            )
            pot.append(p_inst)
            fp.append(_fv(rec, "FPMed"))
            om.append(max(0.0, _fv(rec, "CosO&M")))
            q = _fv(rec, "QMax")
            qv = _table_value(mxtb_t.get(code), st.year, st.month)
            if qv is not None:
                q = qv if q <= 0 else min(q, qv)
            qmax.append(q)
            qm = max(0.0, _fv(rec, "QMin")) if on else 0.0
            qmin.append(min(qm, q) if q > 0 else qm)
            vm = _fv(rec, "VMax", vmax)
            xo = _table_value(vmxo_t.get(code), st.year, st.month)
            if xo is not None and xo > vmin:
                vm = min(vm, xo)
            ve = _table_value(vesp_t.get(code), st.year, st.month)
            if ve is not None and ve > vmin:
                vm = min(vm, ve)
            emax.append(vm)
            vo = _table_value(vmin_t.get(code), st.year, st.month)
            soft_emin.append(max(0.0, vo) if vo is not None else 0.0)
            va = _table_value(vale_t.get(code), st.year, st.month)
            alert.append(max(0.0, va) if va is not None else 0.0)
            mo = _table_value(mnto_t.get(code), st.year, st.month) or 0.0
            min_out.append(max(mo, _fv(rec, "MinV+T")) if on else 0.0)
            xo2 = _table_value(mxto_t.get(code), st.year, st.month)
            max_out.append(xo2 if xo2 and xo2 > 0 else 0.0)
            ir = _table_value(rieg_t.get(code), st.year, st.month)
            irrig.append(max(0.0, ir) if ir else 0.0)
            row: list[float] = []
            row_soft: list[float] = []
            for b in range(1, nb + 1):
                hi = p_inst * avail
                rv = _table_value(rrme.get(("h", code)), st.year, st.month, b)
                if rv:
                    hi *= max(0.0, 1.0 - rv / 100.0)
                floor = 0.0
                for t in rgme.get(("H", code), []):
                    v = _table_value(t, st.year, st.month, b)
                    if v is None or not on:
                        continue
                    if t.sense == "<":
                        hi = min(hi, v)
                    elif t.sense in (">", "="):
                        floor = max(floor, v)
                floor = min(floor, hi)
                any_soft = any_soft or floor > 0
                row.append(hi)
                row_soft.append(floor)
            pmax.append(row)
            soft.append(row_soft)
        vmin_tab = vmin_t.get(code)
        vale_tab = vale_t.get(code)
        mnto_tab = mnto_t.get(code)
        mxto_tab = mxto_t.get(code)
        rieg_tab = rieg_t.get(code)
        hydro = SddpHydro(
            code=code,
            name=base.get("Nombre", f"h{code}"),
            station=to_int(base.get("PV")) or 0,
            downstream=to_int(rec0.get("TAA")) or None,
            spill_to=to_int(rec0.get("VAA")) or None,
            active=active,
            pot=pot,
            pmax=pmax,
            fp=fp,
            qmax=qmax,
            bus=gen_bus.get((1, code)),
            vmin=vmin,
            vmax=vmax,
            eini=eini,
            emax=emax,
            soft_emin=soft_emin,
            soft_emin_cost=(
                (vmin_tab.penalty or 0.0) * pen_hm3 if vmin_tab is not None else 0.0
            ),
            alert_emin=alert if any(v > 0 for v in alert) else [],
            alert_cost=(
                max(vale_tab.penalty or 0.0, 0.0) * pen_hm3
                if vale_tab is not None
                else 0.0
            ),
            alert_auto=_is_auto_penalty(vale_tab),
            min_outflow=min_out,
            min_outflow_cost=(
                max(mnto_tab.penalty or 0.0, 0.0) * pen_hm3 * HM3_PER_M3S_H
                if mnto_tab is not None
                else 0.0
            ),
            max_outflow=max_out,
            irrigation=irrig,
            irrigation_cost=(
                max(rieg_tab.penalty or 0.0, 0.0) * pen_hm3 * HM3_PER_M3S_H
                if rieg_tab is not None
                else 0.0
            ),
            min_turbine=qmin if any(v > 0 for v in qmin) else [],
            pmin_soft=soft if any_soft else None,
            om_cost=om if any(v > 0 for v in om) else [],
            seepage=_seepage_curve(rec0),
            seepage_to=to_int(rec0.get("faa")) or None,
        )
        out.append(hydro)
        if not legacy_auto_penalty:
            if _is_auto_penalty(vmin_tab) and any(v > 0 for v in soft_emin):
                auto_rows.append((hydro, "vmin"))
            if _is_auto_penalty(mnto_tab) and any(v > 0 for v in min_out):
                auto_rows.append((hydro, "mnto"))
        if model_max_outflow and mxto_tab is not None and any(max_out):
            if _is_auto_penalty(mxto_tab):
                auto_rows.append((hydro, "mxto"))
            else:
                hydro.max_outflow_cost = (
                    max(mxto_tab.penalty or 0.0, 0.0) * pen_hm3 * HM3_PER_M3S_H
                )
    vesp = [h.name for h in out if h.code in vesp_t]
    if vesp:
        skipped.append(
            f"hydro: flood-control ceiling (vesp, volumen de espera) of "
            f"{len(vesp)} plant(s) is a hard emax = min(VMax, vmxo, vesp) "
            f"(PSR: the reservoir is physically smaller; Penal ignored): "
            f"{', '.join(vesp)}"
        )
    skipped.append(
        "hydro: production-factor × volume curves, evaporation, "
        "non-controllable spill (VNC) not modelled — FPMed used"
    )
    _route_dropped_inflows(out, dropped, dropped_names, case_dir, skipped)
    _apply_auto_penalties(out, auto_rows, dropped, ctl.deficit_cost)
    capped = [
        h.name
        for h in out
        if any(v > 0 for v in h.max_outflow) and h.max_outflow_cost <= 0
    ]
    if capped:
        skipped.append(
            f"hydro: maximum total outflow (mxtome) not modelled for {len(capped)} "
            "plant(s)"
            + ("" if model_max_outflow else " (--no-max-outflow)")
            + f": {', '.join(capped)}"
        )
    return out


def _is_auto_penalty(table: MonthlyTable | None) -> bool:
    """``True`` for a PSR "automatic" penalty: ``Penal: -1`` or no value."""
    return table is not None and (table.penalty is None or table.penalty < 0)


def accumulated_production_factor(
    hydros: list[SddpHydro],
    dropped: dict[int, tuple[int, int | None]] | None = None,
    *,
    bypass: dict[int, int | None] | None = None,
) -> dict[int, float]:
    """Sum of the production factors [MW/(m³/s)] along each turbined path.

    For every plant and stage: its own FPMed plus that of every plant
    reached through ``TAA``, counting only the plants in service in that
    stage; the result is the largest of those sums over the stages.
    Out-of-service plants are skipped and the path continues at their
    bypass target (``dropped`` as built by the hydro loader, or the plain
    ``bypass`` map ``code -> next``); a cycle is followed once.
    """
    by_code = {h.code: h for h in hydros}
    nxt_of = dict(bypass or {})
    nxt_of.update({c: nxt for c, (_st, nxt) in (dropped or {}).items()})

    def resolve(code: int | None) -> int | None:
        seen: set[int] = set()
        while code is not None and code not in by_code and code not in seen:
            seen.add(code)
            code = nxt_of.get(code)
        return code if code in by_code else None

    nstages = max((len(h.fp) for h in hydros), default=0)
    out: dict[int, float] = {}
    for h in hydros:
        best = 0.0
        for s in range(nstages):
            total = 0.0
            seen: set[int] = set()
            cur: int | None = h.code
            while cur is not None and cur not in seen:
                seen.add(cur)
                plant = by_code[cur]
                if s < len(plant.fp) and (s >= len(plant.active) or plant.active[s]):
                    total += plant.fp[s]
                cur = resolve(plant.downstream)
            best = max(best, total)
        out[h.code] = best
    return out


def _apply_auto_penalties(
    hydros: list[SddpHydro],
    rows: list[tuple[SddpHydro, str]],
    dropped: dict[int, tuple[int, int | None]],
    deficit_cost: float,
) -> None:
    """Price the PSR "automatic" (``-1``) penalties of *rows*.

    PSR: 1.1 × deficit cost × Σ production coefficients of the plant and
    of the plants downstream.  In $/(m³/s·h) that is
    ``1.1 × deficit [$/MWh] × Σ FPMed [MW/(m³/s)]``; in $/hm³ divide by
    :data:`HM3_PER_M3S_H`.  A plant with no generation downstream (Σ = 0)
    takes the largest Σ of the system, so the row still dominates any use
    of the water.
    """
    if not rows:
        return
    acc = accumulated_production_factor(hydros, dropped)
    fallback = max(acc.values(), default=0.0) or 1.0
    for h, kind in rows:
        rho = acc.get(h.code, 0.0) or fallback
        flow_cost = AUTO_PENALTY_FACTOR * deficit_cost * rho  # $/(m³/s·h)
        if kind == "vmin":
            h.soft_emin_cost = flow_cost / HM3_PER_M3S_H
        elif kind == "mnto":
            h.min_outflow_cost = flow_cost
        else:
            h.max_outflow_cost = flow_cost
        logger.info(
            "hydro %s: %s penalty automatic (PSR -1) = 1.1 x %g $/MWh x "
            "%.4g MW/(m3/s) = %.6g $/(m3/s.h)",
            h.name,
            kind,
            deficit_cost,
            rho,
            flow_cost,
        )


def _max_thermal_cost(thermals: list[SddpThermal]) -> float:
    """Most expensive thermal generation cost [$/MWh] of the study.

    Only stages where the plant can generate count, so a placeholder cost
    of a unit with no capacity does not set the price.
    """
    return max(
        (
            c
            for t in thermals
            for c, row in zip(t.gcost, t.pmax)
            if any(v > 0 for v in row)
        ),
        default=0.0,
    )


def _apply_alert_volumes(
    hydros: list[SddpHydro],
    max_thermal_cost: float,
    bypass: dict[int, int | None],
    skipped: list[str],
) -> None:
    """Keep the useful part of the ``vale`` alert volumes and price it.

    PSR's alert curve is a soft floor above the minimum operative volume
    (``vmin``): its automatic penalty (``Penal: -1``) is 1.1 × the cost of
    the most expensive thermal, so the alert gives way only to avoid
    rationing (SDDP User Manual §5.6).  In $/hm³ that is ``1.1 ×
    max gcost [$/MWh] × ρ [MWh/hm³]``, with ``ρ`` the accumulated
    production factor of the plant and of every plant downstream.

    A stage whose alert value is not above the operating minimum
    (``max(VMin, vmin operative)``) is redundant and gets no row (0); a
    plant redundant in every stage is dropped with an INFO log.  The
    value is capped at the stage ceiling ``emax``.
    """
    rows = [h for h in hydros if h.alert_emin]
    if not rows:
        return
    acc = accumulated_production_factor(hydros, bypass=bypass)
    fallback = max(acc.values(), default=0.0) or 1.0
    kept: list[str] = []
    redundant: list[str] = []
    for h in rows:
        out: list[float] = []
        for t, v in enumerate(h.alert_emin):
            floor = h.vmin
            if h.soft_emin_cost > 0 and t < len(h.soft_emin):
                floor = max(floor, h.soft_emin[t])
            ceil = h.emax[t] if t < len(h.emax) else h.vmax
            out.append(min(v, ceil) if v > floor + 1e-9 and h.has_storage else 0.0)
        if not any(v > 0 for v in out):
            logger.info(
                "hydro %s: alert volume (vale) <= the operating minimum in "
                "every stage: redundant, skipped",
                h.name,
            )
            redundant.append(h.name)
            h.alert_emin = []
            continue
        h.alert_emin = out
        if h.alert_auto:
            rho = acc.get(h.code, 0.0) or fallback
            h.alert_cost = AUTO_PENALTY_FACTOR * max_thermal_cost * rho / HM3_PER_M3S_H
            logger.info(
                "hydro %s: alert volume penalty automatic (PSR -1) = 1.1 x "
                "%g $/MWh x %.6g MWh/hm3 = %.6g $/hm3",
                h.name,
                max_thermal_cost,
                rho / HM3_PER_M3S_H,
                h.alert_cost,
            )
        if h.alert_cost <= 0:
            redundant.append(h.name)
            h.alert_emin = []
            continue
        kept.append(h.name)
    if redundant:
        skipped.append(
            f"hydro: alert volume (vale) of {len(redundant)} plant(s) not "
            "above the operating minimum (or unpriced): no row: " + ", ".join(redundant)
        )
    if kept:
        skipped.append(
            f"hydro: alert volume (vale) of {len(kept)} plant(s) as a second "
            "soft floor on the end-of-stage volume (user constraints "
            "vale_<plant>_<stage>): " + ", ".join(kept)
        )


def _load_risk_curve(
    case_dir: Path,
    sfx: str,
    stages: list[StageInfo],
    ctl: SddpControl,
    max_thermal_cost: float,
    skipped: list[str],
) -> SddpRiskCurve | None:
    """Risk-aversion curve (CAR) of the study system, ``AVRS != 0``.

    ``cari<xx>.dat`` gives, per stage, the minimum stored energy at the
    end of the stage in % of the system's maximum storable energy (SDDP
    User Manual §11.7; Methodology §4.11, eq. 4.18).  ``Penal: -1`` (PSR
    reference penalty) = 1.1 × the most expensive thermal [$/MWh]; an
    explicit penalty is taken in $/MWh, as PSR states it.
    """
    mf = _opt_monthly(case_dir, f"carime{sfx}.dat", f"cari{sfx}.dat")
    if mf is None or not mf.tables:
        return None
    if not ctl.risk_aversion:
        skipped.append("risk-aversion curve (cari*.dat): not represented (AVRS 0)")
        return None
    sys_path = find_case_file(case_dir, "sistem.dat", "Sistem.dat")
    num = _study_system_number(sys_path) if sys_path is not None else None
    table = next((t for t in mf.tables if t.code == num), None)
    if table is None and len(mf.tables) == 1:
        table = mf.tables[0]
    if table is None:
        skipped.append(
            f"risk-aversion curve (cari*.dat): no table for system {num}: not modelled"
        )
        return None
    car = []
    for st in stages:
        v = _table_value(table, st.year, st.month)
        car.append(max(0.0, min(100.0, v)) / 100.0 if v is not None else 0.0)
    if not any(v > 0 for v in car):
        return None
    auto = _is_auto_penalty(table)
    penalty = AUTO_PENALTY_FACTOR * max_thermal_cost if auto else (table.penalty or 0.0)
    if penalty <= 0:
        skipped.append("risk-aversion curve (cari*.dat): zero penalty: not modelled")
        return None
    logger.info(
        "risk-aversion curve %s: %d stage rows, %.4g-%.4g %% of the maximum "
        "storable energy, penalty %s = %.6g $/MWh",
        table.name or num,
        sum(1 for v in car if v > 0),
        100 * min(v for v in car if v > 0),
        100 * max(car),
        "automatic (PSR -1: 1.1 x most expensive thermal)" if auto else "explicit",
        penalty,
    )
    return SddpRiskCurve(name=table.name or f"sys{num}", car=car, penalty=penalty)


def _study_system_number(path: Path) -> int | None:
    """``NUM`` of the study system (first record of ``sistem.dat``)."""
    for ln in read_lines(path)[1:]:
        v = to_int(ln[:5])
        if v is not None:
            return v
    return None


def _initial_volume(
    rec: dict[str, str],
    vmin: float,
    vmax: float,
    cota_vol: list[tuple[str, str]],
) -> float:
    """Initial stored volume [hm³] from ``VInic`` and its type ``tini``.

    ``tini`` 0 (default): per-unit of the useful volume; 1: elevation
    [m], converted with the ``Cota``/``Vol`` table of the plant.
    """
    if vmax <= vmin:
        return 0.0
    vinic = _fv(rec, "VInic")
    if int(_fv(rec, "tini")) == 1:
        pts = sorted((_fv(rec, c), _fv(rec, v)) for c, v in cota_vol if _fv(rec, c) > 0)
        if len(pts) >= 2:
            if vinic <= pts[0][0]:
                vol = pts[0][1]
            elif vinic >= pts[-1][0]:
                vol = pts[-1][1]
            else:
                vol = pts[-1][1]
                for (h0, v0), (h1, v1) in zip(pts, pts[1:]):
                    if h0 <= vinic <= h1:
                        vol = v0 + (v1 - v0) * (vinic - h0) / max(h1 - h0, 1e-9)
                        break
            return max(vmin, min(vmax, vol))
        return vmin + 0.5 * (vmax - vmin)
    return vmin + max(0.0, min(1.0, vinic)) * (vmax - vmin)


# PSR SDDP "riego prioritario" default (SDDP Manual de Metodologia, sec. 4.7):
# 1.1 x deficit cost x sum of the production coefficients of the plant and
# the plants downstream of it, i.e. the energy that the withheld water would
# produce, valued above rationing.
_PRIORITY_FACTOR = 1.1


def _upstream_closure(
    hydros: list[SddpHydro], bypass: dict[int, int | None]
) -> dict[int, set[int]]:
    """Plants whose turbined (``TAA``) or spilled (``VAA``) water can reach
    each plant, the plant itself included."""
    codes = {h.code for h in hydros}

    def resolve(code: int | None) -> int | None:
        seen: set[int] = set()
        while code is not None and code not in codes and code not in seen:
            seen.add(code)
            code = bypass.get(code)
        return code if code in codes else None

    feeds: dict[int, set[int]] = {c: set() for c in codes}
    for h in hydros:
        for d in (resolve(h.downstream), resolve(h.spill_to)):
            if d is not None and d != h.code:
                feeds[d].add(h.code)
    out: dict[int, set[int]] = {}
    for c in codes:
        seen, todo = {c}, [c]
        while todo:
            for u in feeds[todo.pop()]:
                if u not in seen:
                    seen.add(u)
                    todo.append(u)
        out[c] = seen
    return out


def _apply_outflow_rules(  # noqa: PLR0913  # pylint: disable=too-many-arguments,too-many-locals,too-many-branches,too-many-statements
    hydros: list[SddpHydro],
    inflows: dict[int, list[list[float]]],
    stages: list[StageInfo],
    deficit_cost: float,
    bypass: dict[int, int | None],
    mode: str,
    skipped: list[str],
    *,
    qmin_mode: str = "soft",
) -> None:
    """Irrigation (``riegme``), minimum total outflow (``mntome``) and
    minimum turbined flow (``chidro`` ``QMin``).

    ``mode`` (``--irrigation-mode``) rules irrigation and minimum total
    outflow; ``qmin_mode`` (``--qmin``) rules the minimum turbined flow,
    independently of ``mode``.

    A HARD requirement is a binding rule (no slack): before imposing it, a
    deliverability screen caps every stage's hard requirement at the water
    that can physically reach the plant in every scenario -- the natural
    inflows of the plant and of all plants upstream of it (turbined or
    spilled water) plus the storage of those reservoirs above their
    minimum, less the water the other plants of the closure take out of
    the river on its way: their irrigation (a withdrawal), and their
    minimum turbined / total outflow when their turbined water (``TAA``)
    leaves towards another river (screened values for the upstream plants,
    processed first; original ones for same-closure siblings).  A minimum
    release that flows on to the plant is not a loss: it arrives there, so
    it only forces the shared storage to be drawn earlier (the screen draws
    at least the release floors arriving from upstream).  The part that is
    not deliverable is removed and listed in the conversion notes.  The
    minimum turbined flow also bounds the total outflow from below, so a
    stage needs ``irrigation + max(minimum
    outflow, minimum turbined)``; a shortfall is taken from the irrigation
    first, then from both minimums.  Soft requirements never enter the
    screen (a soft minimum turbined flow counts as 0 there).

    A SOFT requirement prices its violation: the ``.dat`` penalty when it
    is given; when it is 0 the PSR default for priority irrigation (SDDP
    Manual de Metodologia sec. 4.7): 1.1 x deficit cost x the production
    coefficient of the plant and of the plants downstream of it.  The same
    default is used for a minimum outflow with no penalty (the manual
    leaves that one to the user).  PSR relaxes the minimum turbined flow
    with a slack priced "high" (Manual de Metodologia sec. 3.3.3); the
    same default prices it.
    """
    req = [
        h
        for h in hydros
        if any(v > 0 for v in [*h.irrigation, *h.min_outflow, *h.min_turbine])
    ]
    if not req:
        return
    rules_hard = mode == "hard"
    qm_hard = qmin_mode == "hard"
    # ── soft requirements: price them ────────────────────────────────────
    soft_rules = [] if rules_hard else ["irrigation", "minimum outflow"]
    soft_qm = [] if qm_hard else [h for h in req if any(v > 0 for v in h.min_turbine)]
    if soft_qm:
        soft_rules.append("minimum turbined")
    if soft_rules:
        fp = accumulated_production_factor(hydros, bypass=bypass)
        # no generation downstream: the largest sum of the system, as the
        # automatic penalties do (a zero cost would be written as hard)
        fallback = max(fp.values(), default=0.0) or 1.0
        dflt = 0
        for h in req:
            pen = _PRIORITY_FACTOR * deficit_cost * (fp[h.code] or fallback)
            if not rules_hard:
                if any(v > 0 for v in h.irrigation) and h.irrigation_cost <= 0:
                    h.irrigation_cost, dflt = pen, dflt + 1
                if any(v > 0 for v in h.min_outflow) and h.min_outflow_cost <= 0:
                    h.min_outflow_cost, dflt = pen, dflt + 1
            if (
                not qm_hard
                and any(v > 0 for v in h.min_turbine)
                and h.min_turbine_cost <= 0
            ):
                h.min_turbine_cost, dflt = pen, dflt + 1
        skipped.append(
            f"{'/'.join(soft_rules)}: soft (irrigation_mode {mode}, "
            f"qmin {qmin_mode}); {dflt} requirement(s) without a .dat penalty "
            "priced at the PSR priority-irrigation default 1.1 x deficit cost "
            "x downstream production coefficients"
        )
    # ── hard requirements: deliverability screen ─────────────────────────
    hard_rules = (["irrigation", "minimum outflow"] if rules_hard else []) + (
        ["minimum turbined"] if qm_hard else []
    )
    nst = len(stages)

    def _pad(vals: list[float], hard: bool) -> list[float]:
        return (list(vals) + [0.0] * (nst - len(vals))) if hard else [0.0] * nst

    # Original hard requirements (irrigation, minimum outflow, minimum
    # turbined) per plant; soft components are 0 here.
    orig = {
        h.code: (
            _pad(h.irrigation, rules_hard),
            _pad(h.min_outflow, rules_hard),
            _pad(h.min_turbine, qm_hard),
        )
        for h in req
    }
    hreq = [h for h in req if any(v > 0 for comp in orig[h.code] for v in comp)]
    if not hreq:
        return
    orig = {h.code: orig[h.code] for h in hreq}
    owner: dict[int, int] = {}
    for h in hydros:
        if h.station and h.station in inflows:
            owner.setdefault(h.station, h.code)
    by_code = {h.code: h for h in hydros}
    stations = {
        h.code: [
            st
            for st in [
                *([h.station] if h.station and owner.get(h.station) == h.code else []),
                *h.extra_stations,
            ]
            if st in inflows
        ]
        for h in hydros
    }
    closure = _upstream_closure(hydros, bypass)
    codes = set(by_code)

    def _resolve(code: int | None) -> int | None:
        seen: set[int] = set()
        while code is not None and code not in codes and code not in seen:
            seen.add(code)
            code = bypass.get(code)
        return code if code in codes else None

    taa = {h.code: _resolve(h.downstream) for h in hydros}
    feeders: dict[int, list[int]] = {c: [] for c in codes}
    for h in hydros:
        targets = {taa[h.code], _resolve(h.spill_to)} - {None, h.code}
        for d in targets:
            if d is not None:
                feeders[d].append(h.code)
    nscn = max((len(v) for v in inflows.values()), default=0)
    hours = [sum(st.durations) for st in stages]
    adjusted: list[str] = []
    zero = [0.0] * nst
    # Screened hard requirements of the plants already processed;
    # same-closure siblings processed later are conservatively charged at
    # their original (unscreened) need.
    screened: dict[int, tuple[list[float], list[float], list[float]]] = {}

    # Storage volume [hm3] each processed plant draws from its closure
    # bucket, per hydrological scenario; charged to a downstream plant only
    # when that plant's release is diverted away from it.
    consumed_vol: dict[int, list[float]] = {}

    def _reqs(c: int) -> tuple[list[float], list[float], list[float]]:
        return screened.get(c, orig.get(c, (zero, zero, zero)))

    def _release_floor(c: int, s: int, seen: frozenset[int]) -> float:
        """Minimum release of ``c`` (its own floors, or what its feeders
        must pass through it, storage absorption ignored: an upper bound)."""
        _cirr, cmo, cqm = _reqs(c)
        passed = sum(
            _release_floor(u, s, seen | {u}) for u in feeders[c] if u not in seen
        )
        return max(cmo[s], cqm[s], passed)

    # Upstream plants first, so their (screened) requirements are known below.
    for h in sorted(hreq, key=lambda x: len(closure[x.code])):
        up = closure[h.code]
        irr, mo, qm = (list(v) for v in orig[h.code])
        cap = [float("inf")] * nst
        # Closure members whose turbined water leaves towards another river
        # (TAA not in the closure): their release floors are lost to ``h``.
        diverted = {c for c in up if c != h.code and taa[c] not in up}
        consumed_vol[h.code] = []
        for k in range(max(nscn, 1)):
            vol0 = sum(
                max(0.0, by_code[c].eini - by_code[c].vmin)
                for c in up
                if by_code[c].has_storage
            )
            # Storage a diverted upstream plant already drew for its own
            # floors left the river (conservative: its stage floors are
            # netted out below as well).
            vol0 = max(
                0.0,
                vol0
                - sum(
                    consumed_vol[c][k]
                    for c in diverted
                    if c in consumed_vol and k < len(consumed_vol[c])
                ),
            )
            vol = vol0
            vmax = sum(
                by_code[c].vmax - by_code[c].vmin for c in up if by_code[c].has_storage
            )
            for s, hrs in enumerate(hours):
                q = sum(
                    inflows[st][k][s] if k < len(inflows[st]) else 0.0
                    for c in up
                    for st in stations[c]
                )
                # Net out the water the other closure members take out of
                # the river: irrigation always, release floors only when
                # the turbined water is diverted away from ``h``.
                for c in up:
                    if c == h.code or c not in orig:
                        continue
                    cirr, cmo, cqm = _reqs(c)
                    q -= cirr[s] + (max(cmo[s], cqm[s]) if c in diverted else 0.0)
                avail = max(0.0, q + vol / (hrs * HM3_PER_M3S_H))  # m3/s
                cap[s] = min(cap[s], avail)
                arriving = sum(
                    _release_floor(u, s, frozenset({h.code, u}))
                    for u in feeders[h.code]
                    if u not in diverted
                )
                need = irr[s] + max(mo[s], qm[s], arriving)
                vol = min(
                    vmax, max(0.0, vol + (q - min(need, avail)) * hrs * HM3_PER_M3S_H)
                )
            consumed_vol[h.code].append(vol0 - vol)
        cut_hm3 = 0.0
        for s in range(nst):
            need = irr[s] + max(mo[s], qm[s])
            if need > cap[s] + 1e-9:
                short = need - cap[s]
                cut_hm3 += short * hours[s] * HM3_PER_M3S_H
                take = min(short, irr[s])
                irr[s] -= take
                rest = max(0.0, cap[s] - irr[s])
                mo[s] = min(mo[s], rest)
                qm[s] = min(qm[s], rest)
        screened[h.code] = (irr, mo, qm)
        if cut_hm3 > 0:
            adjusted.append(f"{h.name} -{cut_hm3:.1f} hm3")
        if rules_hard:
            if cut_hm3 > 0:
                h.irrigation = irr if h.irrigation else h.irrigation
                h.min_outflow = mo if h.min_outflow else h.min_outflow
            h.irrigation_cost = 0.0
            h.min_outflow_cost = 0.0
        if qm_hard:
            if cut_hm3 > 0:
                h.min_turbine = qm if h.min_turbine else h.min_turbine
            h.min_turbine_cost = 0.0
    skipped.append(
        f"{'/'.join(hard_rules)}: hard for {len(hreq)} plant(s) "
        f"(irrigation_mode {mode}, qmin {qmin_mode}); deliverability screen "
        "against the natural inflow incl. upstream turbined/spilled water and "
        "upstream storage: "
        + (
            f"{len(adjusted)} plant(s) reduced: {', '.join(adjusted)}"
            if adjusted
            else "all deliverable"
        )
    )


def _seepage_curve(rec: dict[str, str]) -> list[tuple[float, float]]:
    """``(volume hm³, filtration m³/s)`` points of a ``chidro`` record.

    The ``Filt1..5`` / ``Vol1..5`` table (third ``Vol`` group of the
    header, ``Vol1@3`` …; User Manual §5.1.6): empty when every
    filtration is zero.  Points are sorted by volume, duplicates dropped.
    """
    pts: dict[float, float] = {}
    for i in range(1, 6):
        f = to_float(rec.get(f"Filt{i}"))
        v = to_float(rec.get(f"Vol{i}@3"))
        if f is None or v is None:
            continue
        pts.setdefault(v, max(0.0, f))
    if not any(f > 0 for f in pts.values()):
        return []
    return sorted(pts.items())


def _route_dropped_inflows(  # noqa: PLR0913
    hydros: list[SddpHydro],
    dropped: dict[int, tuple[int, int | None]],
    names: dict[int, str],
    case_dir: Path,
    skipped: list[str],
) -> None:
    """Hand the natural inflow of out-of-service plants to the next plant.

    A plant that never operates in the horizon is not modelled, but its
    incremental inflow still reaches the river: walk its downstream chain
    (VAA, else TAA) through other dropped plants until an in-service plant
    is found and add the station there.

    The station is added only when that plant's own station carries no
    flow in ``hinflw`` (missing or all zero).  PSR's station topology
    (``htopol``) cannot tell a lateral (incremental) series from a total
    flow that a downstream station already contains: UPME's ``EXPHid3A``
    station 202 (mean 749 m³/s) is the Cauca upstream of Ituango, already
    inside PESCADERO's station 169 (935 m³/s), and rerouting it doubled
    PESCADERO's inflow (1,725 m³/s).  A downstream gauge with its own
    positive record may already contain the lateral flow, so there the
    dropped station stays unmodelled; a dead gauge (e.g. COES'
    all-zero Machupicchu station 862, whose river flow the base puts at
    the never-built upstream plants' stations) cannot contain anything,
    so there the water is routed down.  Plants that exist in the horizon
    keep their own station and waterway as usual.
    """
    names_by_code = {h.code: h.name for h in hydros}
    by_code = {h.code: h for h in hydros}
    owned = {h.station for h in hydros if h.station}
    # The whole record, not the study's years: a dead gauge is dead in
    # every historical year.  No hinflw -> no evidence to route on: the
    # stations stay unmodelled rather than risk a double-count.
    inflow_names = ("hinflw_w.dat", "hinflw.dat") if _WEEKLY.get() else ("hinflw.dat",)
    path = find_case_file(case_dir, *inflow_names)
    hist = parse_hist_inflows(path) if path is not None else None
    routed: list[str] = []
    lost: list[str] = []
    for code, (station, down) in dropped.items():
        if not station or station in owned:
            continue
        seen = {code}
        while down is not None and down in dropped and down not in seen:
            seen.add(down)
            down = dropped[down][1]
        target = by_code.get(down) if down is not None else None
        label = f"{names.get(code, code)} (station {station})"
        if target is None or hist is None:
            lost.append(label)
            continue
        own = hist.get(target.station, {}) if target.station else {}
        down_name = names_by_code.get(down, str(down)) if down is not None else "?"
        if any(v > 0 for v in own.values()):
            # The target's own series may already contain this flow.
            lost.append(f"{label} not routed: {down_name} has its own inflow")
            continue
        if station not in target.extra_stations:
            target.extra_stations.append(station)
        owned.add(station)
        routed.append(f"{label} -> {down_name}")
    if routed:
        skipped.append(
            f"hydro: inflow stations of never-built plant(s) routed to the "
            "next in-service plant downstream (dead own gauge; cannot "
            f"double-count): {', '.join(routed)}"
        )
    if lost:
        skipped.append(
            f"hydro: inflow stations of {len(lost)} plant(s) never built in "
            "the horizon are not modelled (PSR station topology cannot tell "
            "lateral from total flow; rerouting double-counted EXPHid3A into "
            f"PESCADERO): {', '.join(lost)}"
        )


def _load_renewables(
    case_dir: Path,
    sfx: str,
    stages: list[StageInfo],
    gen_bus: dict[tuple[int, int], int] | None = None,
) -> list[SddpRenewable]:
    path = _sys_file(case_dir, "cgnd", sfx)
    if path is None:
        return []
    _, recs = parse_fw_file(path, key_label="Name")
    site_path = find_case_file(case_dir, f"gndsite{sfx}.dat")
    sites = (
        {
            to_int(r.get("Code")): r.get("Name", "").strip()
            for r in parse_csv_dat(site_path)
        }
        if site_path
        else {}
    )
    mod_path = find_case_file(case_dir, f"mgnd{sfx}.dat")
    mods = _group_mods(parse_dated_fw_file(mod_path), "Num") if mod_path else {}
    out: list[SddpRenewable] = []
    for base in recs:
        code = to_int(base.get("Num"))
        bus = to_int(base.get("Bus")) or None
        if code is not None and bus is None and gen_bus:
            bus = gen_bus.get((3, code))
        if code is None or bus is None:
            continue
        rmods = mods.get(code, [])
        entry = _entry_date(base.get("Tipo", "0") == "1", rmods)
        if entry is None:
            continue
        caps: list[float] = []
        for st in stages:
            rec = _effective(base, rmods, st.date)
            on = entry <= st.date
            caps.append(_fv(rec, "PotIns") * _fv(rec, "FatOpe", 1.0) if on else 0.0)
        if not any(c > 0 for c in caps):
            continue
        stat = to_int(base.get("Stat")) or code
        out.append(
            SddpRenewable(
                code=code,
                name=base.get("Name", f"r{code}"),
                bus=bus,
                station=sites.get(stat, base.get("Name", "")),
                tech=int(_fv(base, "TechTyp")),
                capacity=caps,
                om_cost=max(0.0, _fv(base, "O&M")),
            )
        )
    return out


def _load_batteries(
    case_dir: Path, sfx: str, stages: list[StageInfo], skipped: list[str]
) -> list[SddpBattery]:
    path = find_case_file(case_dir, f"cbattery{sfx}.dat")
    if path is None:
        return []
    mod_path = find_case_file(case_dir, f"mbattery{sfx}.dat")
    mod_dates: dict[int, list[Date]] = {}
    if mod_path is not None:
        for r in parse_csv_dat(mod_path):
            code = to_int(r.get("Num"))
            y, m, d = (
                to_int(r.get("Year")),
                to_int(r.get("Month")),
                to_int(r.get("Day")),
            )
            if code is not None and y and m:
                mod_dates.setdefault(code, []).append((y, m, d or 1))
    last = stages[-1].date
    out: list[SddpBattery] = []
    for r in parse_csv_dat(path):
        code = to_int(r.get("Num"))
        bus = to_int(r.get("Bus"))
        if code is None or bus is None:
            continue
        future = r.get("Type", "0").strip() == "1"
        dates = sorted(mod_dates.get(code, []))
        if future and (not dates or dates[0] > last):
            continue
        out.append(
            SddpBattery(
                code=code,
                name=r.get("Name", f"bat{code}").strip(),
                bus=bus,
                emin=to_float(r.get("Amin")) or 0.0,
                emax=to_float(r.get("Amax")) or 0.0,
                eini=to_float(r.get("Ainic")) or 0.0,
                pmax=to_float(r.get("Pot")) or 0.0,
                eff_charge=to_float(r.get("RC")) or 1.0,
                eff_discharge=to_float(r.get("RD")) or 1.0,
            )
        )
    if out:
        skipped.append(
            "batteries: monthly blocks are non-chronological — modelled as a "
            "per-stage energy-neutral storage (no inter-stage carry-over)"
        )
    return out


def _record_range(
    hist: dict[int, dict[tuple[int, int], float]], stations: set[int]
) -> tuple[int, int]:
    """Years of the usable historical record of ``hinflw.dat``.

    A year is usable when at least half as many of the study ``stations``
    have 12 valid (non-negative) months as in the best year; the range
    spans the first to the last usable year.  ``-99`` marks a missing
    month in PSR files, and the record often starts (or ends, in the
    current year) with years where few stations are measured.
    """
    used = [hist[c] for c in stations if c in hist] or list(hist.values())
    years = sorted({y for st in used for (y, _) in st})
    full = {
        y: sum(
            1
            for st in used
            if all(st.get((y, m), -1.0) >= 0 for m in range(1, _periods() + 1))
        )
        for y in years
    }
    best = max(full.values(), default=0)
    if best <= 0:
        return (years[0], years[-1]) if years else (0, 0)
    ok = [y for y in years if 2 * full[y] >= best]
    return ok[0], ok[-1]


def _load_inflows_historical(
    hist: dict[int, dict[tuple[int, int], float]],
    ctl: SddpControl,
    stages: list[StageInfo],
    stations: set[int],
    scenarios: list[int],
    first_year: int | None,
) -> tuple[dict[int, list[list[float]]], list[int]]:
    """Historical replay of ``hinflw.dat`` for any ``CAUDALES`` type.

    Scenario ``i`` (0-based) replays hydrological year ``first + i`` and
    advances it with the study year; years past either end of the usable
    record (:func:`_record_range`) wrap around it (cyclic record).
    ``first`` defaults to the latest ``len(scenarios)`` usable years
    before the initial hydrological condition (``ANO COND. INIC.
    HIDRO``).  Missing months (``-99``) take the station's mean of that
    calendar month over the usable record.  This stands in for the PSR
    synthetic PAR(p) series (``CAUDALES 1``), which gtopt does not
    generate.
    """
    ylo, yhi = _record_range(hist, stations)
    span = yhi - ylo + 1
    n = len(scenarios)
    if first_year is None:
        last = min(yhi, (ctl.hydro_initial_year or yhi + 1) - 1)
        first_year = max(ylo, last - n + 1)

    def wrap(y: int) -> int:
        return ylo + (y - ylo) % span

    years = [wrap(first_year + i) for i in range(n)]
    y_start = stages[0].year if stages else 0
    out: dict[int, list[list[float]]] = {}
    for code in sorted(stations):
        series = hist.get(code)
        if series is None:
            continue
        means: dict[int, float] = {}
        for m in range(1, _periods() + 1):
            vals = [
                v
                for (y, mm), v in series.items()
                if mm == m and ylo <= y <= yhi and v >= 0
            ]
            means[m] = sum(vals) / len(vals) if vals else 0.0
        per_scn: list[list[float]] = []
        for hy in years:
            row: list[float] = []
            for st in stages:
                v = series.get((wrap(hy + st.year - y_start), st.month), -1.0)
                row.append(v if v >= 0 else means[st.month])
            per_scn.append(row)
        out[code] = per_scn
    return out, years


# ─────────────────────── inflow history from another case ───────────────────

Hist = dict[int, dict[tuple[int, int], float]]


def _station_plants(case_dir: Path, sfx: str) -> dict[int, set[str]]:
    """``{inflow station (chidro PV): plant names}`` of a PSR case."""
    path = _sys_file(case_dir, "chidro", sfx) or find_case_file(case_dir, "chidro*.dat")
    if path is None:
        return {}
    _, recs = parse_fw_file(path, key_label="Nombre")
    out: dict[int, set[str]] = {}
    for rec in recs:
        st = to_int(rec.get("PV"))
        name = (rec.get("Nombre") or "").strip().upper()
        if st and name:
            out.setdefault(st, set()).add(name)
    return out


def _weekly_shape(series: dict[tuple[int, int], float]) -> dict[int, float]:
    """Mean positive weekly flow of each PSR week (1-52) over the record."""
    out: dict[int, float] = {}
    for w in range(1, 53):
        vals = [v for (_, ww), v in series.items() if ww == w and v > 0]
        out[w] = sum(vals) / len(vals) if vals else 0.0
    return out


def _weeks_by_month(year: int) -> dict[int, list[int]]:
    """PSR weeks (1-52) of ``year`` grouped by the month of their first day."""
    out: dict[int, list[int]] = {}
    for w in range(1, 53):
        out.setdefault(_week_start(year, w)[1], []).append(w)
    return out


def _monthly_to_weekly(
    monthly: dict[tuple[int, int], float], shape: dict[int, float]
) -> dict[tuple[int, int], float]:
    """Disaggregate a monthly series [m³/s] into PSR weeks.

    Each week takes the month of its first day.  Within a month the weeks
    follow ``shape`` (the station's mean weekly flow of the study's own
    weekly record), scaled so that their mean equals the historical
    monthly mean flow, i.e. the month's volume is kept up to the
    7-day-week granularity.  A month whose shape is zero is flat; a
    missing month (``< 0``) stays missing (``-1``).
    """
    out: dict[tuple[int, int], float] = {}
    for y in sorted({y for (y, _) in monthly}):
        for m, weeks in _weeks_by_month(y).items():
            mv = monthly.get((y, m), -1.0)
            tot = sum(shape.get(w, 0.0) for w in weeks)
            for w in weeks:
                if mv < 0:
                    out[(y, w)] = -1.0
                elif tot > 0:
                    out[(y, w)] = mv * len(weeks) * shape.get(w, 0.0) / tot
                else:
                    out[(y, w)] = mv
    return out


def _history_years(other: Path) -> int:
    """Number of usable years of the ``hinflw.dat`` record of ``other``."""
    path = find_case_file(other, "hinflw.dat")
    if path is None:
        raise FileNotFoundError(f"{other}: no hinflw.dat (inflow history)")
    hist = parse_hist_inflows(path)
    token = _WEEKLY.set(False)  # the history file is monthly
    try:
        lo, hi = _record_range(hist, set(hist))
    finally:
        _WEEKLY.reset(token)
    return hi - lo + 1


def _inflow_history(  # noqa: PLR0913  # pylint: disable=too-many-arguments,too-many-locals
    case_dir: Path,
    sfx: str,
    other: Path,
    own: Hist,
    stations: set[int],
    skipped: list[str],
) -> Hist:
    """Inflow history of ``stations`` taken from another PSR case.

    ``other`` holds a long ``hinflw.dat`` (e.g. the UPME monthly base,
    1937-2015).  Stations are mapped by their PSR code, the same in every
    case of one system; the mapping is checked against the plant names of
    both ``chidro`` files and reported.  In a weekly study the monthly
    history is disaggregated with :func:`_monthly_to_weekly` (weekly shape
    of the study's own ``hinflw_w.dat``).  A station missing from the
    history keeps its own weekly shape every year (warned).
    """
    path = find_case_file(other, "hinflw.dat")
    if path is None:
        raise FileNotFoundError(f"{other}: no hinflw.dat (inflow history)")
    monthly = parse_hist_inflows(path)
    weekly = _WEEKLY.get()
    mine = _station_plants(case_dir, sfx)
    theirs = _station_plants(other, sfx)
    years = sorted({y for st in monthly.values() for (y, _) in st})
    out: Hist = {}
    mapped: list[str] = []
    missing: list[int] = []
    for code in sorted(stations):
        src = monthly.get(code)
        names = ",".join(sorted(mine.get(code, set()))) or "?"
        if src is None or not any(v >= 0 for v in src.values()):
            missing.append(code)
            shape = _weekly_shape(own.get(code, {})) if weekly else {}
            if weekly:
                out[code] = {(y, w): shape[w] for y in years for w in range(1, 53)}
            else:
                out[code] = {
                    (y, m): own.get(code, {}).get((y, m), -1.0)
                    for y in years
                    for m in range(1, 13)
                }
            msg = (
                f"inflow history: station {code} ({names}) not in {path}; "
                "kept its own record's mean shape every year"
            )
            logger.warning("%s", msg)
            continue
        other_names = theirs.get(code, set())
        if mine.get(code) and other_names and not mine[code] & other_names:
            msg = (
                f"inflow history: station {code} is {names} here but "
                f"{','.join(sorted(other_names))} in {other}"
            )
            logger.warning("%s", msg)
            skipped.append(msg)
        mapped.append(f"{code}={names}")
        out[code] = (
            _monthly_to_weekly(src, _weekly_shape(own.get(code, {})))
            if weekly
            else dict(src)
        )
    skipped.append(
        f"inflow history from {other.name}/hinflw.dat ({years[0]}-{years[-1]}"
        + (
            ", monthly -> weekly: weekly shape of the study record scaled to "
            "each historical month"
            if weekly
            else ""
        )
        + f"): {len(mapped)}/{len(stations)} stations mapped by PSR code "
        f"[{'; '.join(mapped)}]" + (f"; NOT mapped: {missing}" if missing else "")
    )
    return out


def _load_inflows(
    case_dir: Path,
    ctl: SddpControl,
    stages: list[StageInfo],
    stations: set[int],
    scenarios: list[int],
    *,
    historical: bool = False,
    first_year: int | None = None,
    history: Path | None = None,
    sfx: str = "",
    skipped: list[str] | None = None,
) -> tuple[dict[int, list[list[float]]], list[int]]:
    names = ("hinflw_w.dat", "hinflw.dat") if _WEEKLY.get() else ("hinflw.dat",)
    path = find_case_file(case_dir, *names)
    if history is not None:
        own = parse_hist_inflows(path) if path is not None else {}
        hist_o = _inflow_history(
            case_dir, sfx, history, own, stations, [] if skipped is None else skipped
        )
        return _load_inflows_historical(
            hist_o, ctl, stages, stations, scenarios, first_year
        )
    if path is None:
        return {}, []
    hist = parse_hist_inflows(path)
    if historical:
        return _load_inflows_historical(
            hist, ctl, stages, stations, scenarios, first_year
        )
    y0 = ctl.hydro_initial_year or min(y for st in hist.values() for (y, _) in st)
    y_start = stages[0].year if stages else 0
    years = [y0 + s - 1 for s in scenarios]
    out: dict[int, list[list[float]]] = {}
    for code in sorted(stations):
        series = hist.get(code)
        if series is None:
            continue
        per_scn: list[list[float]] = []
        for s_i, hy in enumerate(years):
            row: list[float] = []
            for st in stages:
                # Keep the calendar month (seasonality); advance the
                # historical year with the study year.
                key = (hy + st.year - y_start, st.month)
                v = series.get(key)
                if v is None:
                    _raise_no_record(path, series, code, scenarios[s_i], hy, st, key)
                row.append(max(0.0, v))
            per_scn.append(row)
        out[code] = per_scn
    return out, years


def _raise_no_record(  # noqa: PLR0913  # pylint: disable=too-many-arguments
    path: Path,
    series: dict[tuple[int, int], float],
    code: int,
    scenario: int,
    first: int,
    st: StageInfo,
    key: tuple[int, int],
) -> NoReturn:
    """The PSR replay needs a year past the ``hinflw`` record: an error.

    Series ``s`` replays the historical years ``first``, ``first + 1``,
    ... consecutively, buffer years included; PSR does not wrap the
    record, so a missing year is never filled with a copy or zeros.
    """
    ys = sorted({y for (y, _) in series})
    raise ValueError(
        f"{path.name}: series {scenario} (historical year {first}) needs "
        f"year {key[0]} period {key[1]} of station {code} for stage "
        f"{st.label}, outside the record {ys[0]}-{ys[-1]}; reduce "
        "--num-scenarios / --additional-years, or use --inflow-mode "
        "historical (wraps the record)"
    )


def _load_profiles(
    case_dir: Path,
    sfx: str,
    nb_tag: str,
    stages: list[StageInfo],
    scenarios: list[int],
    stations: set[str],
) -> dict[str, list[Grid]]:
    if not stations:
        return {}
    path = find_case_file(case_dir, *_tagged("blrenw", nb_tag, sfx))
    years = {st.year for st in stages}
    names, rows = parse_block_profiles(path, years=years) if path else ([], {})
    path0 = find_case_file(
        case_dir, f"blrenw{nb_tag}{sfx}0.dat", f"blrenw{nb_tag}0.dat"
    )
    names0, rows0 = parse_block_profiles(path0) if path0 else ([], {})
    path_s = find_case_file(case_dir, *_tagged("gndme", nb_tag, sfx))
    names_s, rows_s = parse_stage_profiles(path_s) if path_s else ([], {})
    idx = {n: i for i, n in enumerate(names)}
    idx0 = {n: i for i, n in enumerate(names0)}
    idx_s = {n: i for i, n in enumerate(names_s)}
    nb = len(stages[0].durations)
    scn_avail = sorted({k[0] for k in rows}) or [1]
    out: dict[str, list[Grid]] = {}
    for name in sorted(stations):
        i = idx.get(name)
        i0 = idx0.get(name)
        i_s = idx_s.get(name)
        if i is None and i0 is None and i_s is None:
            continue
        per_scn: list[Grid] = []
        for s in scenarios:
            scn = s if s in scn_avail else scn_avail[(s - 1) % len(scn_avail)]
            grid: Grid = []
            for k, st in enumerate(stages):
                row: list[float] = []
                for b in range(1, nb + 1):
                    v = None
                    if i_s is not None:
                        vals_s = rows_s.get((scn, k + 1, b)) or rows_s.get(
                            (1, k + 1, b)
                        )
                        if vals_s is not None and i_s < len(vals_s):
                            v = vals_s[i_s]
                    if v is None and i is not None:
                        vals = rows.get((scn, st.year, st.month, b))
                        if vals is not None and i < len(vals):
                            v = vals[i]
                    if v is None and i0 is not None:
                        vals0 = rows0.get((scn, 0, st.month, b)) or rows0.get(
                            (1, 0, st.month, b)
                        )
                        if vals0 is not None and i0 < len(vals0):
                            v = vals0[i0]
                    row.append(max(0.0, min(1.0, v if v is not None else 1.0)))
                grid.append(row)
            per_scn.append(grid)
        out[name] = per_scn
    return out


_UNBUSED = -1  # placeholder bus of a plant missing from ``dbus``


class _BusLookup(dict[tuple[int, int], int]):
    """``dbus`` plant -> bus map that records (and optionally places) misses.

    ``fallback`` = :data:`_UNBUSED` places every plant missing from the
    network file on a placeholder bus (uninodal studies, where PSR SDDP
    needs no bus connection); ``None`` keeps the miss (plant dropped).
    """

    def __init__(self, base: dict[tuple[int, int], int], fallback: int | None):
        super().__init__(base)
        self.fallback = fallback
        self.missing: set[tuple[int, int]] = set()

    def get(self, key: tuple[int, int], default: Any = None) -> Any:
        v = super().get(key)
        if v is None:
            self.missing.add(key)
            return self.fallback if self.fallback is not None else default
        return v


def _collapse_to_single_bus(
    buses: dict[int, str],
    thermals: list[SddpThermal],
    hydros: list[SddpHydro],
    renewables: list[SddpRenewable],
    batteries: list[SddpBattery],
    demands: dict[int, Grid],
    stages: list[StageInfo],
) -> tuple[dict[int, str], dict[int, float], list[SddpLine], dict[int, Grid]]:
    """Move every element to one system bus (uninodal study).

    Elements whose bus is not in ``dbus`` keep it (the writer drops them
    exactly as on the network path), except plants on the
    :data:`_UNBUSED` placeholder (``unbused_plants`` nearest/system), which join
    the system bus; demand is summed bus by bus.
    """
    bus = 1
    buses = {**buses, _UNBUSED: "unbused"}
    for t in thermals:
        if t.bus in buses:
            t.bus = bus
    for r in renewables:
        if r.bus in buses:
            r.bus = bus
    for bt in batteries:
        if bt.bus in buses:
            bt.bus = bus
    for h in hydros:
        if h.bus is not None and h.bus in buses:
            h.bus = bus
    nb = len(stages[0].durations) if stages else 0
    total: Grid = [[0.0] * nb for _ in stages]
    for b, grid in demands.items():
        if buses and (b not in buses or b == _UNBUSED):
            continue
        for row_t, row in zip(total, grid):
            for k, v in enumerate(row):
                row_t[k] += v
    return {bus: "system"}, {}, [], ({bus: total} if demands else {})


def _area_names(case_dir: Path) -> dict[str, int]:
    """``darea.dat`` → ``{AREA NAME: area number}``."""
    path = find_case_file(case_dir, "darea.dat")
    out: dict[str, int] = {}
    if path is None:
        return out
    for ln in read_lines(path):
        tok = ln.split()
        if len(tok) >= 2 and tok[0].isdigit():
            out[" ".join(tok[1:]).upper()] = int(tok[0])
    return out


def _main_bus(
    buses: dict[int, str],
    kv: dict[int, float],
    lines: list[SddpLine],
    area_of: dict[int, int],
    area: int | None = None,
    own: set[int] | None = None,
) -> int | None:
    """Main bus of an area (all buses when ``area`` is None): most
    connected circuits, then highest kV.  ``own`` restricts the search
    to the buses of the system being converted (a multi-system ``dbus``
    also lists the neighbours' buses)."""
    degree: dict[int, int] = {}
    for ln in lines:
        for b in (ln.from_bus, ln.to_bus):
            degree[b] = degree.get(b, 0) + 1
    cand = [
        b
        for b in buses
        if b != _UNBUSED
        and degree.get(b)
        and (area is None or area_of.get(b) == area)
        and (own is None or not own or b in own)
    ]
    if not cand:
        return None
    return max(cand, key=lambda b: (degree.get(b, 0), kv.get(b, 0.0), -b))


def _plant_bus_names_from_case(other: Path, sfx: str) -> dict[str, str]:
    """``{PLANT NAME: bus name}`` of another PSR case (e.g. the XM operating
    base) from its ``dbus`` and its ``ctermi``/``chidro`` plant names."""
    bus_path = find_case_file(other, "dbus.dat")
    if bus_path is None:
        return {}
    buses, gen_bus = parse_dbus(bus_path)
    out: dict[str, str] = {}
    for tg, stem in ((2, "ctermi"), (1, "chidro")):
        path = _sys_file(other, stem, sfx)
        if path is None:
            continue
        _, recs = parse_fw_file(path, key_label="Nombre")
        for rec in recs:
            code = to_int(rec.get("Num") or rec.get("NUM"))
            name = (rec.get("Nombre") or "").strip().upper()
            bus = gen_bus.get((tg, code)) if code is not None else None
            if name and bus in buses:
                out.setdefault(name, buses[bus])
    return out


def _read_bus_map_file(path: Path) -> dict[str, str]:
    """``plant,bus`` CSV (``bus`` = a bus name or ``area:<AREA NAME>``)."""
    import csv  # pylint: disable=import-outside-toplevel

    out: dict[str, str] = {}
    with open(path, newline="", encoding="utf-8") as fh:
        for row in csv.reader(fh):
            if len(row) < 2 or row[0].startswith("#") or row[0].lower() == "plant":
                continue
            out[row[0].strip().upper()] = row[1].strip()
    return out


def _plant_mw(p: Any) -> float:
    """Installed MW of a thermal / hydro / renewable plant record."""
    if isinstance(p, SddpHydro):
        return max(p.pot, default=0.0)
    if isinstance(p, SddpRenewable):
        return max(p.capacity, default=0.0)
    return float(p.capacity)


def _place_unbused(  # noqa: PLR0913
    case_dir: Path,
    sfx: str,
    plants: list[Any],
    buses: dict[int, str],
    kv: dict[int, float],
    lines: list[SddpLine],
    *,
    bus_map_case: Path | None,
    bus_map_file: Path | None,
    skipped: list[str],
    own: set[int] | None = None,
) -> None:
    """Give a network bus to every plant left on :data:`_UNBUSED`.

    Routes, first hit wins: (1) the bus of the same plant name in
    ``bus_map_case`` (another PSR case) when this case has a bus of that
    name; (2) ``bus_map_file`` (``plant,bus`` or ``plant,area:NAME``,
    the latter = main bus of that area); (3) the main bus of the system
    (WARNING).  Plants without capacity are dropped as before.
    """
    by_case = _plant_bus_names_from_case(bus_map_case, sfx) if bus_map_case else {}
    by_file = _read_bus_map_file(bus_map_file) if bus_map_file else {}
    bus_path = find_case_file(case_dir, "dbus.dat")
    area_of = parse_dbus_areas(bus_path) if bus_path else {}
    areas = _area_names(case_dir)
    num_of = {name.strip().upper(): num for num, name in buses.items()}
    routes: dict[str, list[tuple[str, float, str]]] = {}
    for p in plants:
        if p.bus != _UNBUSED:
            continue
        cap = _plant_mw(p)
        if cap <= 0:
            p.bus = None
            continue
        key = p.name.strip().upper()
        bus: int | None = None
        route = ""
        cand = by_case.get(key)
        if cand is not None and cand.strip().upper() in num_of:
            bus, route = num_of[cand.strip().upper()], "bus_map_case"
        if bus is None and key in by_file:
            val = by_file[key]
            if val.lower().startswith("area:"):
                area = areas.get(val[5:].strip().upper())
                bus = _main_bus(buses, kv, lines, area_of, area, own) if area else None
                route = "area main bus"
            elif val.strip().upper() in num_of:
                bus, route = num_of[val.strip().upper()], "bus_map_file"
        if bus is None:
            bus, route = (
                _main_bus(buses, kv, lines, area_of, None, own),
                "system main bus",
            )
            logger.warning(
                "plant %s (%.0f MW) has no dbus bus and no mapping: placed on "
                "the system main bus %s",
                p.name,
                cap,
                buses.get(bus, str(bus)) if bus is not None else "-",
            )
        p.bus = bus
        where = buses.get(bus, str(bus)) if bus is not None else "-"
        routes.setdefault(route, []).append((p.name, cap, where))
    if bus_map_case is not None and "bus_map_case" not in routes:
        routes["bus_map_case"] = []
    for route, rows in routes.items():
        skipped.append(
            f"unbused plants via {route}: {len(rows)} plant(s), "
            f"{sum(c for _, c, _ in rows):.0f} MW: "
            + ", ".join(f"{n}->{b}" for n, _, b in rows)
        )


def _note_unbused(
    gen_bus: _BusLookup,
    thermals: list[SddpThermal],
    hydros: list[SddpHydro],
    renewables: list[SddpRenewable],
    placed: bool,
    skipped: list[str],
) -> None:
    """Conversion note for the plants ``dbus`` does not connect."""
    if not gen_bus.missing:
        return
    kinds = {1: "hydro", 2: "thermal", 3: "renewable"}
    cap: dict[tuple[int, int], tuple[str, float]] = {}
    for t in thermals:
        cap[(2, t.code)] = (t.name, t.capacity)
    for h in hydros:
        cap[(1, h.code)] = (h.name, max(h.pot, default=0.0))
    for r in renewables:
        cap[(3, r.code)] = (r.name, max(r.capacity, default=0.0))
    rows = sorted(k for k in gen_bus.missing if k[0] in kinds)
    if placed:
        named = [cap[k] for k in rows if k in cap and cap[k][1] > 0]
        if named:
            skipped.append(
                f"{len(named)} plant(s) without a dbus bus placed on the system bus "
                f"({sum(c for _, c in named):.0f} MW, uninodal study): "
                + ", ".join(n for n, _ in named)
            )
    else:
        rows = [k for k in rows if k not in cap or cap[k][1] > 0]
        if rows:
            skipped.append(
                f"{len(rows)} plant(s) without a dbus bus dropped: "
                + ", ".join(
                    cap[k][0] if k in cap else f"{kinds[k[0]]} {k[1]}" for k in rows
                )
            )


def load_sddp_block_case(  # noqa: PLR0913  # pylint: disable=too-many-arguments
    case_dir: str | Path,
    *,
    num_scenarios: int | None = None,
    deficit_segments: str = "first",
    legacy_auto_penalty: bool = False,
    max_outflow: bool = True,
    network: str = "auto",
    inflow_mode: str = "auto",
    hydro_first_year: int | None = None,
    bus_load_factors: str = "cumulative",
    sum_circuits: bool = True,
    unbused_plants: str = "nearest",
    open_circuits: bool = True,
    bus_map_case: str | Path | None = None,
    bus_map_file: str | Path | None = None,
    irrigation_mode: str = "hard",
    additional_years: str | int = "auto",
    inflow_history_from: str | Path | None = None,
    qmin: str = "soft",
) -> SddpBlockCase:
    """Parse a PSR SDDP block study into a :class:`SddpBlockCase`.

    Args:
        case_dir: PSR case directory (``sddp.dat`` + ``*<sfx>.dat``).
        num_scenarios: Keep only the first N historical series (default:
            all ``NUMERO DE SERIES``); with ``inflow_mode="historical"`` it
            sets the number of historical years replayed, which may exceed
            ``NUMERO DE SERIES``.
        deficit_segments: ``"first"`` (default), ``"all"`` or ``"split"``;
            only decides
            whether a multi-segment deficit curve is reported as simplified
            (the split itself happens in the writer).
        legacy_auto_penalty: Restore the old handling of PSR "automatic"
            penalties (``Penal: -1``): ``vminme`` rows dropped, ``mntome``
            rows enforced as hard floors.  Default: priced at the PSR
            automatic penalty (1.1 × deficit cost × Σ production factors).
        max_outflow: Model ``mxtome`` (maximum total outflow) as a soft
            cap on turbined + spilled flow (default); ``False`` skips it.
        network: ``"auto"`` (default) follows ``REPRESENTACION DE LA RED``
            of ``sddp.dat``: ``0`` (uninodal study) collapses the case to
            one bus with no lines, as PSR SDDP solves it; ``"on"`` keeps
            the ``dbus``/``dcirc`` network whatever the flag (the former
            behaviour); ``"off"`` always collapses it.
        inflow_mode: ``"psr"`` replays ``hinflw.dat`` only for
            ``CAUDALES 2`` (historical) and builds one scenario otherwise
            (the former behaviour); ``"historical"`` always replays
            ``NUMERO DE SERIES`` historical years (wrapping the record,
            filling missing ``-99`` months, see
            :func:`_load_inflows_historical`); ``"auto"`` (default) is
            ``"historical"`` for ``CAUDALES 1`` (synthetic PAR(p) series,
            which gtopt does not generate) and ``"psr"`` otherwise.
        sum_circuits: model the ``csumcirc``/``msumcirc`` transmission
            cuts as user constraints on a network run (default); ``False``
            drops them (former behaviour).  Uninodal runs never use them.
        bus_load_factors: ``"cumulative"`` (default) or ``"snapshot"``
            reading of dated ``dbf`` records, see :func:`_load_demands`.
        unbused_plants: plants (thermal, hydro, renewable) that ``dbus``
            does not connect to any bus (UPME bases leave every expansion
            candidate out of ``dbus``).  Uninodal studies: ``"nearest"``
            (default) and ``"system"`` put them on the system bus, as PSR
            SDDP runs them without a network.  Network studies:
            ``"nearest"`` resolves each through ``bus_map_case``, then
            ``bus_map_file``, then the system main bus (WARNING), see
            :func:`_place_unbused`; ``"system"`` uses the system main bus
            for all.  ``"drop"`` drops them (the former behaviour); every
            placement is listed in the conversion notes.
        bus_map_case: another PSR case (e.g. the XM operating base) whose
            ``dbus`` gives the bus name of a plant of the same name.
        bus_map_file: ``plant,bus`` CSV; ``bus`` is a bus name or
            ``area:<AREA NAME>`` (main bus of that ``darea`` area).
        open_circuits: an ``mcirc`` record with the ``99999.99999`` R/X
            sentinel switches the circuit out: inactive while open
            (default); ``False`` keeps it as a line with its base
            reactance and the 1 MW sentinel rating (former behaviour,
            which locks the angles of both ends together).
        hydro_first_year: first historical year replayed in
            ``"historical"`` mode (default: the latest years before the
            initial hydrological condition).
        irrigation_mode: ``"hard"`` (default) imposes irrigation and
            minimum total outflow as binding rules after a deliverability
            screen against the inflows; ``"soft"`` prices their violation
            (the ``.dat`` penalty, else the PSR priority-irrigation
            default), for comparison.  See :func:`_apply_outflow_rules`.
        additional_years: buffer years appended to the horizon:
            ``"auto"`` (default) = ``NUMERO DE ANOS ADICIONAL`` of
            ``sddp.dat`` (faithful to the source), an integer ``N >= 0``
            overrides it (``0`` = none).  See :func:`_append_buffer_years`.
        inflow_history_from: another PSR case of the same system whose
            ``hinflw.dat`` (a long, usually monthly, record) replaces the
            study's inflow record: historical replay of ``num_scenarios``
            years (default: all), monthly -> weekly in a weekly study.  See
            :func:`_inflow_history`.
        qmin: the ``chidro`` ``QMin`` minimum turbined flow (PSR
            "min_turbine"), capped at the turbine capacity and at the
            generator's available power.  ``"soft"`` (default, PSR
            semantics, SDDP Manual sec. 3.3.3) prices its violation (the
            ``.dat`` penalty, else 1.1 x deficit cost x the accumulated
            production factor) whatever ``irrigation_mode`` is, and keeps
            it out of the hard deliverability screen; ``"hard"`` imposes
            it as a binding rule after the deliverability screen;
            ``"off"`` ignores it.
    """
    if irrigation_mode not in ("hard", "soft"):
        raise ValueError(
            f"irrigation_mode must be hard or soft, not {irrigation_mode!r}"
        )
    if qmin not in ("soft", "hard", "off"):
        raise ValueError(f"qmin must be soft/hard/off, not {qmin!r}")
    if unbused_plants not in ("nearest", "system", "drop"):
        raise ValueError(
            f"unbused_plants must be nearest/system/drop, not {unbused_plants!r}"
        )
    if network not in ("auto", "on", "off"):
        raise ValueError(f"network must be auto/on/off, not {network!r}")
    if bus_load_factors not in ("cumulative", "snapshot"):
        raise ValueError(
            f"bus_load_factors must be cumulative/snapshot, not {bus_load_factors!r}"
        )
    if inflow_mode not in ("auto", "psr", "historical"):
        raise ValueError(
            f"inflow_mode must be auto/psr/historical, not {inflow_mode!r}"
        )
    case_dir = Path(case_dir)
    ctl_path = find_case_file(case_dir, "sddp.dat")
    if ctl_path is None:
        raise FileNotFoundError(f"{case_dir}: no sddp.dat")
    ctl = parse_sddp_control(ctl_path)
    n_extra = _resolve_additional_years(additional_years, ctl)
    token = _WEEKLY.set(ctl.stage_type == 1)
    try:
        return _load_block_case(
            case_dir,
            ctl,
            num_scenarios=num_scenarios,
            deficit_segments=deficit_segments,
            network=network,
            inflow_mode=inflow_mode,
            hydro_first_year=hydro_first_year,
            bus_load_factors=bus_load_factors,
            sum_circuits=sum_circuits,
            unbused_plants=unbused_plants,
            open_circuits=open_circuits,
            bus_map_case=Path(bus_map_case) if bus_map_case else None,
            bus_map_file=Path(bus_map_file) if bus_map_file else None,
            irrigation_mode=irrigation_mode,
            additional_years=n_extra,
            inflow_history_from=(
                Path(inflow_history_from) if inflow_history_from else None
            ),
            qmin=qmin,
            legacy_auto_penalty=legacy_auto_penalty,
            max_outflow=max_outflow,
        )
    finally:
        _WEEKLY.reset(token)


def _load_block_case(  # noqa: PLR0913  # pylint: disable=too-many-arguments
    case_dir: Path,
    ctl: SddpControl,
    *,
    num_scenarios: int | None,
    deficit_segments: str,
    network: str,
    inflow_mode: str,
    hydro_first_year: int | None,
    bus_load_factors: str,
    sum_circuits: bool,
    unbused_plants: str,
    open_circuits: bool,
    bus_map_case: Path | None,
    bus_map_file: Path | None,
    irrigation_mode: str,
    additional_years: int = 0,
    inflow_history_from: Path | None = None,
    qmin: str = "soft",
    legacy_auto_penalty: bool = False,
    max_outflow: bool = True,
) -> SddpBlockCase:
    """Body of :func:`load_sddp_block_case` (study period already set)."""
    sys_path = find_case_file(case_dir, "sistem.dat", "Sistem.dat")
    sfx = parse_system_suffix(sys_path) if sys_path else ""
    nb_tag = f"{ctl.num_blocks:03d}" if ctl.num_blocks else ""
    skipped: list[str] = []
    if len(ctl.deficit_segments) > 1 and deficit_segments not in ("all", "split"):
        skipped.append(
            "deficit cost curve "
            + ", ".join(f"{p:g}%@{c:g}" for p, c in ctl.deficit_segments)
            + f": single demand_fail_cost = first segment ({ctl.deficit_cost:g} $/MWh)"
        )

    stages = _load_stages(case_dir, ctl, nb_tag, sfx)
    historical = (
        inflow_history_from is not None
        or inflow_mode == "historical"
        or (inflow_mode == "auto" and ctl.inflow_type == 1)
    )
    n_scn = ctl.num_series if (historical or ctl.inflow_type == 2) else 1
    if inflow_history_from is not None:
        # Replay of another case's history: N years (default: every year
        # of its record).
        n_scn = num_scenarios or _history_years(inflow_history_from)
    elif num_scenarios and inflow_mode == "historical":
        # Explicit historical replay: N consecutive historical years, even
        # more than NUMERO DE SERIES (a policy study may carry 1 series).
        n_scn = num_scenarios
    elif num_scenarios:
        n_scn = min(n_scn, num_scenarios) if n_scn else num_scenarios
    scenarios = list(range(1, max(1, n_scn) + 1))

    buses, kv, gen_bus0, lines = _load_network(
        case_dir, stages, skipped, open_circuits=open_circuits
    )
    use_net = network == "on" or (network == "auto" and ctl.use_network)
    place = unbused_plants != "drop" and len(buses) > 1
    gen_bus = _BusLookup(gen_bus0, _UNBUSED if place else None)
    thermals = _load_thermals(
        case_dir,
        sfx,
        nb_tag,
        stages,
        gen_bus,
        skipped,
        use_schedule=ctl.use_maintenance_schedule,
    )
    bypass: dict[int, int | None] = {}
    hydros = _load_hydros(
        case_dir,
        sfx,
        nb_tag,
        stages,
        gen_bus,
        ctl,
        skipped,
        bypass=bypass,
        legacy_auto_penalty=legacy_auto_penalty,
        model_max_outflow=max_outflow,
    )
    with_qmin = [h for h in hydros if h.min_turbine]
    if with_qmin and qmin == "off":
        for h in with_qmin:
            h.min_turbine = []
        skipped.append(
            f"hydro: minimum turbined flow (chidro QMin) of {len(with_qmin)} "
            "plant(s) not modelled (--qmin off)"
        )
    max_cost = _max_thermal_cost(thermals)
    _apply_alert_volumes(hydros, max_cost, bypass, skipped)
    risk = _load_risk_curve(case_dir, sfx, stages, ctl, max_cost, skipped)
    renewables = _load_renewables(case_dir, sfx, stages, gen_bus)
    batteries = _load_batteries(case_dir, sfx, stages, skipped)
    demands = _load_demands(
        case_dir, sfx, nb_tag, stages, skipped, bus_load_factors=bus_load_factors
    )
    if buses:
        orphan = sorted(b for b in demands if b not in buses)
        if orphan:
            lost = sum(
                v * h
                for b in orphan
                for row, st in zip(demands[b], stages)
                for v, h in zip(row, st.durations)
            )
            for b in orphan:
                del demands[b]
            skipped.append(
                f"demand at bus(es) missing from dbus dropped: {orphan} "
                f"({lost / 1e3:.1f} GWh)"
            )
    if use_net and place:
        _place_unbused(
            case_dir,
            sfx,
            [*thermals, *hydros, *renewables],
            buses,
            kv,
            lines,
            bus_map_case=bus_map_case if unbused_plants == "nearest" else None,
            bus_map_file=bus_map_file if unbused_plants == "nearest" else None,
            skipped=skipped,
            own=set(demands)
            | {t.bus for t in thermals if t.bus in buses}
            | {h.bus for h in hydros if h.bus is not None and h.bus in buses}
            | {r.bus for r in renewables if r.bus in buses},
        )
    else:
        _note_unbused(gen_bus, thermals, hydros, renewables, place, skipped)
    sum_limits: list[SddpSumLimit] = []
    has_csum = find_case_file(case_dir, "csumcirc.dat") is not None
    if use_net and sum_circuits:
        sum_limits = _load_sum_limits(case_dir, stages, lines, skipped)
    elif use_net and has_csum:
        skipped.append("csumcirc/msumcirc: sum-of-circuit-flow limits not modelled")
    if not use_net and (len(buses) > 1 or lines):
        buses, kv, lines, demands = _collapse_to_single_bus(
            buses, thermals, hydros, renewables, batteries, demands, stages
        )
        skipped.append(
            "network: uninodal study (REPRESENTACION DE LA RED 0): one bus, no lines"
        )
    profiles = _load_profiles(
        case_dir, sfx, nb_tag, stages, scenarios, {r.station for r in renewables}
    )
    no_prof = sorted({r.name for r in renewables if r.station not in profiles})
    if no_prof:
        skipped.append(
            f"renewables without a block profile (dispatchable up to capacity): "
            f"{', '.join(no_prof)}"
        )
    for name, pattern in (
        ("joint reserve requirements (rsme/resger)", f"rsme*{sfx}.dat"),
        ("gas network (sisgas/intgas/demgas)", "sisgas.dat"),
        ("hourly chronology (hrload/hrrenw/hrbmap)", f"hrload{sfx}.dat"),
    ):
        if any(case_dir.glob(pattern + "*")):
            skipped.append(f"{name}: not modelled")

    n_buffer = _append_buffer_years(
        additional_years,
        stages,
        {
            "thermals": thermals,
            "hydros": hydros,
            "renewables": renewables,
            "lines": lines,
            "sum_limits": sum_limits,
            "risk": [risk] if risk is not None else [],
        },
        demands,
        profiles,
        skipped,
    )
    # Inflows over the whole stage list, buffer stages included: each
    # forward series runs on into the next historical years (PSR), so no
    # scenario sees the same hydrological year twice.
    stations = {s for h in hydros for s in [h.station, *h.extra_stations] if s}
    inflows, hydro_years = _load_inflows(
        case_dir,
        ctl,
        stages,
        stations,
        scenarios,
        historical=historical,
        first_year=hydro_first_year,
        history=inflow_history_from,
        sfx=sfx,
        skipped=skipped,
    )
    if historical and ctl.inflow_type != 2 and hydro_years and not inflow_history_from:
        skipped.append(
            f"inflows: CAUDALES {ctl.inflow_type} (synthetic) replaced by "
            f"{len(hydro_years)} historical years "
            f"{min(hydro_years)}-{max(hydro_years)} of hinflw.dat "
            "(missing months = station monthly mean)"
        )
    if n_buffer:
        skipped.append(
            f"buffer inflows: the forward series continue through the "
            f"{n_buffer} buffer stages (next historical years)"
        )
    _apply_outflow_rules(
        hydros,
        inflows,
        stages,
        ctl.deficit_cost,
        bypass,
        irrigation_mode,
        skipped,
        qmin_mode=qmin,
    )
    case = SddpBlockCase(
        control=ctl,
        suffix=sfx,
        stages=stages,
        scenarios=scenarios,
        hydro_years=hydro_years,
        buses=buses,
        bus_kv=kv,
        lines=lines,
        thermals=thermals,
        hydros=hydros,
        renewables=renewables,
        batteries=batteries,
        demands=demands,
        inflows=inflows,
        profiles=profiles,
        skipped=skipped,
        hydro_bypass=bypass,
        sum_limits=sum_limits,
        buffer_stages=n_buffer,
        risk_curve=risk,
    )
    logger.info(
        "loaded PSR SDDP block case %s (sfx=%s): %d stages × %d blocks, "
        "%d scenarios, %d buses, %d lines, %d thermals, %d hydros "
        "(%d reservoirs), %d renewables, %d batteries, %d demand buses",
        case_dir.name,
        sfx,
        len(stages),
        case.num_blocks,
        len(scenarios),
        len(buses),
        len(lines),
        len(thermals),
        len(hydros),
        sum(1 for h in hydros if h.has_storage),
        len(renewables),
        len(batteries),
        len(demands),
    )
    return case


def summarize(case: SddpBlockCase) -> dict[str, Any]:
    """Key aggregate figures (for ``--info`` and validation reports)."""
    hours = [sum(st.durations) for st in case.stages]
    dem_gwh = sum(
        g[s][b] * case.stages[s].durations[b] / 1000.0
        for g in case.demands.values()
        for s in range(len(case.stages))
        for b in range(case.num_blocks)
    )
    tech_names = {
        0: "other",
        1: "wind",
        2: "solar",
        3: "biomass",
        4: "small hydro",
        5: "csp",
    }
    ren_mw: dict[str, float] = {}
    for r in case.renewables:
        key = tech_names.get(r.tech, f"tech{r.tech}")
        ren_mw[key] = ren_mw.get(key, 0.0) + r.capacity[0]
    return {
        "stages": len(case.stages),
        "blocks": case.num_blocks,
        "hours": sum(hours),
        "scenarios": len(case.scenarios),
        "buses": len(case.buses),
        "lines": len(case.lines),
        "thermals": len(case.thermals),
        "thermal_mw": sum(t.capacity for t in case.thermals),
        "hydros": len(case.hydros),
        "hydro_mw": sum(h.pot[0] for h in case.hydros),
        "reservoirs": sum(1 for h in case.hydros if h.has_storage),
        "renewables": len(case.renewables),
        "renewable_mw": ren_mw,
        "batteries": len(case.batteries),
        "demand_buses": len(case.demands),
        "demand_gwh": dem_gwh,
    }
