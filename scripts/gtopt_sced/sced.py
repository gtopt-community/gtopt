# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Rolling look-ahead SCED at 1..60-minute intervals around a solved case.

One step = one gtopt LP over a window of ``horizon`` intervals; the
first ``binding`` intervals are kept (dispatch, LMPs, storage), the rest
are advisory.  The window then rolls forward by ``binding`` intervals
and the binding results become the next step's initial state:

* commitments: ``fixed_status`` per interval from the upstream run's
  ``Commitment/status_sol`` (the block holding each interval); the
  unit-commitment-only rows (min up/down, start counts, commitment
  periods) are dropped -- the status is given;
* ramps: the upstream ``Commitment.ramp_up/ramp_down`` [MW/h] are kept
  (gtopt scales them by the interval duration); ``--ramps`` adds or
  overrides rates in MW/min, for units without a commitment through a
  relaxed must-run commitment that only carries the ramp rows;
* ``initial_power`` = the previous binding output (first step: the
  upstream output of the block holding the start);
* storage: ``eini`` = the previous binding end state; the window end is
  coupled to the upstream trajectory (``target``: ``efin`` = upstream
  level at the window end; ``value``: the same target, soft, shortfall
  priced at the upstream storage dual -- the water value; ``free``);
* forecasts: every time-varying field of the case is resampled from the
  upstream blocks to the interval grid (``step`` or ``linear``);
  measurements of the snapshot replace the binding interval
  (optionally biasing the look-ahead by the same error, ``persist``).

A step whose LP is not optimal keeps the previous setpoints (the
fallback of an online dispatcher that misses its deadline) and is
flagged in ``intervals.csv``.
"""

from __future__ import annotations

import copy
import csv
import json
import logging
import math
import subprocess
import time
from collections.abc import Sequence
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any

import numpy as np
from gtopt_shared.case_reader import GtoptCase, TimeGrid
from gtopt_shared.results_reader import GtoptResults
from gtopt_shared.uc_times import MIN_UP_BY_TYPE, longest_min_up_time

from gtopt_sced.snapshot import SnapshotSource, Snapshot
from gtopt_sced.timegrid import IntervalGrid, block_edges, block_index_at, resample

logger = logging.getLogger(__name__)

#: Time-varying fields resampled to the interval grid, per system array.
TIME_FIELDS: dict[str, tuple[str, tuple[str, ...]]] = {
    "demand_array": ("Demand", ("lmax", "lmin", "fcost", "qload")),
    "generator_array": ("Generator", ("pmax", "pmin", "gcost")),
    "generator_profile_array": ("GeneratorProfile", ("profile",)),
    "demand_profile_array": ("DemandProfile", ("profile",)),
    "line_array": ("Line", ("tmax_ab", "tmax_ba")),
    "commitment_array": ("Commitment", ("pmin", "ramp_up", "ramp_down")),
    "flow_array": ("Flow", ("discharge",)),
}
#: Fields typed scenario x stage x block in gtopt (inline arrays of depth 3).
STB_FIELDS = frozenset({"profile", "discharge"})
#: Commitment keys that only matter while the status is a decision.
UC_ONLY_KEYS = (
    "min_up_time",
    *MIN_UP_BY_TYPE,
    "initial_start_type",
    "min_down_time",
    "max_starts",
    "min_starts",
    "starts_scope",
    "initial_hours",
    "ini_hours_up",
    "ini_hours_down",
    "commitment_period",
    "commitment_grid",
    "cycle",
    "long_transition",
    "must_run",
    "fixed_status",
)
#: Storage arrays: (class dir, level stream, value dual stream).
STORAGE: dict[str, tuple[str, str, str]] = {
    "battery_array": ("Battery", "energy_sol", "energy_dual"),
    "reservoir_array": ("Reservoir", "energy_sol", "water_value_dual"),
}
COUPLINGS = ("target", "value", "free")
RECOMMIT = ("off", "fast", "all")


def is_free_unit(commitment: dict[str, Any], cfg: ScedConfig) -> bool:
    """Whether a commitment's status is re-optimised in the window.

    ``recommit = fast``: units whose min up and min down times are both
    within ``fast_start_hours`` (unset counts as 0; the longest of the min
    up times by start type) -- the same rule as
    gtopt's ``Commitment.fast_start`` auto rule for
    ``pricing_mode = fast_start``; an explicit ``fast_start`` wins.
    ``all``: every unit; ``off`` (default): none, the window is an LP.
    """
    if cfg.recommit == "off":
        return False
    if cfg.recommit == "all":
        return True
    if commitment.get("fast_start") is not None:
        return bool(commitment["fast_start"])
    h = cfg.fast_start_hours
    return (
        longest_min_up_time(commitment) <= h
        and float(commitment.get("min_down_time") or 0.0) <= h
    )


CORRECTIONS = ("none", "persist")


@dataclass(slots=True)
class ScedConfig:
    """Options of a rolling SCED run."""

    interval_minutes: int = 5
    horizon: int = 12
    binding: int = 1
    start_minute: float = 0.0
    steps: int = 1
    resample_mode: str = "step"
    storage_coupling: str = "value"
    forecast_correction: str = "none"
    scenario_index: int = 0
    #: generator name -> (ramp up, ramp down) [MW/min]
    ramps: dict[str, tuple[float, float]] = field(default_factory=dict)
    extra_args: Sequence[str] = ()
    #: Coarser look-ahead after the ``horizon`` near intervals (e.g. 4 x 15
    #: min after 12 x 5 min): variable granularity, fine near, coarse far.
    far_minutes: int | None = None
    far_count: int = 0
    #: Re-commitment (MIP window): ``off`` | ``fast`` | ``all``.
    recommit: str = "off"
    fast_start_hours: float = 1.0
    #: Tiered scheme: re-solve a short window as a MIP when the LP leaves
    #: more than ``shortfall_mw`` unserved (or fails).
    recommit_on_shortfall: bool = False
    shortfall_mw: float = 1.0e-3
    #: Warm-start each window from the previous window's saved basis with
    #: the dual simplex (only bounds / RHS change between windows).
    warm_basis: bool = False

    def __post_init__(self) -> None:
        """Validate the option combination."""
        IntervalGrid(
            self.start_minute,
            self.interval_minutes,
            self.horizon,
            self.far_minutes,
            self.far_count,
        )
        if not 1 <= self.binding <= self.horizon:
            raise ValueError("binding intervals must be in [1, horizon]")
        if self.steps < 1:
            raise ValueError("steps must be >= 1")
        if self.resample_mode not in ("step", "linear"):
            raise ValueError("resample mode must be step | linear")
        if self.storage_coupling not in COUPLINGS:
            raise ValueError(f"storage coupling must be one of {COUPLINGS}")
        if self.recommit not in RECOMMIT:
            raise ValueError(f"recommit must be one of {RECOMMIT}")
        if self.forecast_correction not in CORRECTIONS:
            raise ValueError(f"forecast correction must be one of {CORRECTIONS}")
        for name, (ru, rd) in self.ramps.items():
            if not (ru >= 0.0 and rd >= 0.0):
                raise ValueError(f"ramps of {name} must be >= 0 MW/min")


@dataclass(slots=True)
class State:
    """Carried from the binding intervals of one step to the next."""

    power: dict[str, float] = field(default_factory=dict)  # generator -> MW
    status: dict[str, float] = field(default_factory=dict)  # commitment -> u
    level: dict[tuple[str, str], float] = field(default_factory=dict)
    #: commitment -> [(t0 [h], t1 [h], u)]: status decided by a
    #: re-commitment window, overriding the upstream schedule.
    plan: dict[str, list[tuple[float, float, float]]] = field(default_factory=dict)


class Upstream:
    """The solved hourly (or any-resolution) case the SCED re-dispatches."""

    def __init__(self, case: GtoptCase, out_dir: str | Path, scenario: int = 0):
        """Bind a loaded case to its output directory."""
        self.case = case
        self.grid: TimeGrid = case.grid
        self.durations = list(self.grid.durations)
        self.results = GtoptResults(out_dir, self.grid)
        self.scenario = scenario
        if not 0 <= scenario < self.grid.n_scenarios:
            raise ValueError(f"scenario index {scenario} out of range")

    @property
    def horizon_hours(self) -> float:
        """Upstream horizon length [h]."""
        return float(sum(self.durations))

    def series(self, class_name: str, elem: dict[str, Any], name: str) -> np.ndarray:
        """Per-block values of a field (NaN where undefined)."""
        return self.case.field(class_name, elem, name)[self.scenario]

    def block_values(self, class_name: str, stream: str, uid: int) -> np.ndarray:
        """Per-block solution / dual values of one element."""
        return self.results.block_of(class_name, stream, uid)[self.scenario]

    def has(self, class_name: str, stream: str) -> bool:
        """Whether the upstream run wrote the stream."""
        return self.results.has(class_name, stream)

    def value_at(self, class_name: str, stream: str, uid: int, t_hours: float) -> float:
        """Value of the upstream block holding ``t_hours``."""
        k = int(block_index_at(self.durations, np.array([t_hours]))[0])
        return float(self.block_values(class_name, stream, uid)[k])

    def level_at(
        self, class_name: str, uid: int, t_hours: float, eini: float | None
    ) -> float | None:
        """Storage level at ``t_hours``, linear between block ends."""
        if not self.has(class_name, "energy_sol"):
            return eini
        ends = self.block_values(class_name, "energy_sol", uid)
        edges = block_edges(self.durations)
        times = edges[1:]
        vals = ends
        if eini is not None:
            times = edges
            vals = np.concatenate([[eini], ends])
        return float(np.interp(t_hours, times, vals))


def _emit(values: np.ndarray, stb: bool) -> Any:
    """A resampled series as a gtopt field: scalar if constant."""
    vals = [float(v) for v in values]
    if all(math.isclose(v, vals[0], rel_tol=0.0, abs_tol=1e-12) for v in vals):
        return vals[0]
    return [[vals]] if stb else [vals]


def _by_name(elements: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {str(e.get("name", e.get("uid"))): e for e in elements}


def _resolve_gen(system: dict[str, Any], ref: Any) -> dict[str, Any] | None:
    for g in system.get("generator_array", []) or []:
        if ref in (g.get("uid"), g.get("name")):
            return g
    return None


def _capacity(gen: dict[str, Any]) -> float | None:
    for key in ("capacity", "pmax"):
        val = gen.get(key)
        if isinstance(val, (int, float)) and val > 0:
            return float(val)
    return None


def build_step(
    up: Upstream,
    cfg: ScedConfig,
    grid: IntervalGrid,
    state: State,
    snap: Snapshot | None = None,
) -> dict[str, Any]:
    """The gtopt planning of one look-ahead window."""
    if snap is not None and snap.gen_mw:
        # Telemetry (state estimate) is the initial output of the window.
        state = State(
            power={**state.power, **snap.gen_mw},
            status=state.status,
            level=state.level,
            plan=state.plan,
        )
    planning = copy.deepcopy(up.case.planning)
    options = planning.setdefault("options", {})
    options["output_format"] = "csv"
    options["output_compression"] = "uncompressed"
    options["input_directory"] = str(Path(up.case.input_root).resolve())
    options["method"] = "monolithic"
    options.pop("output_directory", None)
    planning["simulation"] = {
        "block_array": [
            {"uid": i + 1, "duration": float(d)}
            for i, d in enumerate(grid.durations_hours())
        ],
        "stage_array": [
            {
                "uid": 1,
                "first_block": 0,
                "count_block": grid.total,
                "chronological": True,
            }
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }
    system = planning.setdefault("system", {})
    t0 = grid.start_minute / 60.0
    t_end = t0 + grid.span_hours()
    if t_end > up.horizon_hours + 1e-9:
        raise ValueError(
            f"window ends at {t_end:g} h, beyond the upstream horizon "
            f"({up.horizon_hours:g} h)"
        )

    # 1. Resample the time-varying fields.
    series: dict[tuple[str, int, str], np.ndarray] = {}
    for array, (cls, names) in TIME_FIELDS.items():
        src = up.case.elements(array)
        for idx, elem in enumerate(src):
            for name in names:
                value = elem.get(name)
                if not isinstance(value, (list, str)):
                    continue
                vals = up.series(cls, elem, name)
                if np.all(np.isnan(vals)):
                    continue
                vals = np.where(np.isnan(vals), np.nanmean(vals), vals)
                series[(array, idx, name)] = resample(
                    vals.tolist(), up.durations, grid, cfg.resample_mode
                )

    _check_unresampled(system, series, len(up.durations))

    # 2. Measurements replace the binding interval's forecast.
    if snap is not None:
        _apply_snapshot(system, series, snap, cfg, grid.total)

    for (array, idx, name), vals in series.items():
        system[array][idx][name] = _emit(vals, name in STB_FIELDS)

    # 3. Commitments: status fixed from upstream, state carried.
    mids = grid.mids_hours()
    commitments = system.get("commitment_array", []) or []
    uc_gens: dict[str, dict[str, Any]] = {}
    for c in commitments:
        gen = _resolve_gen(system, c.get("generator"))
        gname = str(gen.get("name")) if gen else None
        cname = str(c.get("name", c.get("uid")))
        uid = int(c["uid"])
        if up.has("Commitment", "status_sol"):
            status = up.block_values("Commitment", "status_sol", uid)
            fixed = np.rint(status[block_index_at(up.durations, mids)])
            if c.get("must_run"):
                fixed[:] = 1.0
            for t_a, t_b, u in state.plan.get(cname, []):
                fixed[(mids >= t_a) & (mids < t_b)] = u
            prev = state.status.get(cname)
            if prev is None:
                k0 = int(block_index_at(up.durations, np.array([t0 - 1e-9]))[0])
                prev = (
                    float(np.rint(status[k0]))
                    if t0 > 0
                    else c.get("initial_status", float(fixed[0]))
                )
            if is_free_unit(c, cfg):
                # Re-commitment: the status stays a decision (MIP); the
                # unit has been in its state long enough (no min up/down
                # carry-over from before the window).
                for key in ("fixed_status", "must_run", "commitment_period"):
                    c.pop(key, None)
                c["initial_hours"] = 1.0e3
                c["relax"] = False
            else:
                for key in UC_ONLY_KEYS:
                    c.pop(key, None)
                c["fixed_status"] = _emit(fixed, False)
                # The status is pinned, so integrality adds nothing: relax
                # it and the window is a pure LP (one solve, LP duals, a
                # basis to warm-start the next window from).  A relaxed
                # v = w > 0 would lend SU / SD ramp room without a real
                # start, so SU / SD stay only where the pinned schedule
                # starts / stops the unit.
                c["relax"] = True
                _pin_transition_ramps(c, gen, fixed, float(prev))
            c["initial_status"] = float(prev)
        if gen is not None and gname is not None:
            uc_gens[gname] = c
            p0 = _initial_power(up, gen, state, t0, cfg.resample_mode)
            if p0 is not None:
                c["initial_power"] = p0
        if gname in cfg.ramps:
            ru, rd = cfg.ramps[gname]
            c["ramp_up"] = 60.0 * ru
            c["ramp_down"] = 60.0 * rd

    if snap is not None:
        _apply_status_and_offers(system, snap)
    tripped = {n for n, on in (snap.status if snap else {}).items() if on < 0.5}

    # 4. Ramp-only commitments for units without one.
    next_uid = 1 + max((int(c["uid"]) for c in commitments), default=0)
    for gname, (ru, rd) in sorted(cfg.ramps.items()):
        if gname in uc_gens or gname in tripped:
            continue
        gen = _resolve_gen(system, gname)
        if gen is None:
            raise ValueError(f"--ramps: no generator named {gname!r}")
        extra: dict[str, Any] = {
            "uid": next_uid,
            "name": f"{gname}__sced_ramp",
            "generator": gen.get("name", gen.get("uid")),
            "relax": True,
            "must_run": True,
            "pmin": 0.0,
            "ramp_up": 60.0 * ru,
            "ramp_down": 60.0 * rd,
            # No start/stop allowance: a relaxed must-run unit must not
            # borrow ramp room from a fractional v = w > 0 pair.
            "startup_ramp": 0.0,
            "shutdown_ramp": 0.0,
            "initial_status": 1.0,
        }
        p0 = _initial_power(up, gen, state, t0, cfg.resample_mode)
        if p0 is not None:
            extra["initial_power"] = p0
        commitments.append(extra)
        next_uid += 1
    if commitments:
        system["commitment_array"] = commitments

    # 5. Storage: carried level, coupled window end.
    for array, (cls, _lvl, dual) in STORAGE.items():
        for elem in system.get(array, []) or []:
            name = str(elem.get("name", elem.get("uid")))
            uid = int(elem["uid"])
            eini0 = elem.get("eini")
            eini0 = float(eini0) if isinstance(eini0, (int, float)) else None
            level = state.level.get((cls, name))
            if level is None:
                level = up.level_at(cls, uid, t0, eini0) if t0 > 0 else eini0
            if level is not None:
                elem["eini"] = level
            elem.pop("efin", None)
            elem.pop("efin_cost", None)
            if cfg.storage_coupling == "free":
                continue
            target = up.level_at(cls, uid, t_end, eini0)
            if target is None:
                continue
            elem["efin"] = target
            if cfg.storage_coupling == "value" and up.has(cls, dual):
                k = int(block_index_at(up.durations, np.array([t_end - 1e-9]))[0])
                value = abs(float(up.block_values(cls, dual, uid)[k]))
                # A 0 dual keeps `efin` hard: a bare `efin_cost: 0` is an
                # input error in gtopt (#1104).
                if value > 0.0:
                    elem["efin_cost"] = value
    return planning


def _apply_status_and_offers(system: dict[str, Any], snap: Snapshot) -> None:
    """Unit outages (``status`` 0) and window offers of a snapshot."""
    gens = _by_name(system.get("generator_array", []) or [])
    for name, price in snap.offer.items():
        if name not in gens:
            raise ValueError(f"snapshot: offer for unknown generator {name!r}")
        gens[name]["gcost"] = float(price)
    for name, on in snap.status.items():
        if name not in gens:
            raise ValueError(f"snapshot: status of unknown generator {name!r}")
        if on >= 0.5:
            continue
        gen = gens[name]
        gen["pmax"] = 0.0
        gen["pmin"] = 0.0
        for c in system.get("commitment_array", []) or []:
            if c.get("generator") in (gen.get("name"), gen.get("uid")):
                c["fixed_status"] = 0.0
                c["initial_status"] = 0.0
                c["initial_power"] = 0.0
                c.pop("must_run", None)
                c["pmin"] = 0.0


def _pin_transition_ramps(
    c: dict[str, Any], gen: dict[str, Any] | None, fixed: np.ndarray, prev: float
) -> None:
    """SU / SD only on the intervals where ``fixed`` starts / stops a unit."""
    before = np.concatenate([[round(prev)], fixed[:-1]])
    starts = (fixed > 0.5) & (before < 0.5)
    stops = (fixed < 0.5) & (before > 0.5)
    cap = _scalar(gen.get("pmax") if gen else None) or _scalar(
        gen.get("capacity") if gen else None
    )
    for key, mask in (("startup_ramp", starts), ("shutdown_ramp", stops)):
        allowance = _scalar(c.get(key)) or cap or 0.0
        c[key] = _emit(np.where(mask, allowance, 0.0), False)


def _scalar(value: Any) -> float | None:
    """Largest value of a numeric field (scalar or inline schedule)."""
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list):
        flat = np.asarray(value, dtype=float).ravel()
        return float(np.nanmax(flat)) if flat.size else None
    return None


def _block_dim(value: Any) -> int | None:
    """Length of the innermost list of an inline schedule."""
    while isinstance(value, list) and value and isinstance(value[0], list):
        value = value[0]
    return len(value) if isinstance(value, list) else None


def _check_unresampled(
    system: dict[str, Any],
    series: dict[tuple[str, int, str], np.ndarray],
    n_blocks: int,
) -> None:
    """Refuse inline per-block fields the window does not resample.

    A field with the upstream block dimension that is not in
    ``TIME_FIELDS`` would be read per window block with the hourly
    index -- wrong values, or an out-of-range error at 1 min.  Cheap
    (one pass over the inline fields), so always on.
    """
    if n_blocks <= 1:
        return
    for array, elems in system.items():
        if not isinstance(elems, list):
            continue
        for idx, elem in enumerate(elems):
            if not isinstance(elem, dict):
                continue
            for name, value in elem.items():
                if (array, idx, name) in series:
                    continue
                if isinstance(value, list) and _block_dim(value) == n_blocks:
                    raise ValueError(
                        f"{array}[{idx}].{name}: per-block schedule not "
                        "resampled by the window (add it to "
                        "gtopt_sced.sced.TIME_FIELDS)"
                    )


def _initial_power(
    up: Upstream, gen: dict[str, Any], state: State, t0: float, mode: str = "step"
) -> float | None:
    gname = str(gen.get("name", gen.get("uid")))
    if gname in state.power:
        return state.power[gname]
    if not up.has("Generator", "generation_sol"):
        return None
    uid = int(gen["uid"])
    if mode == "linear":
        # Same rule as the linear forecast resampling: interpolate the
        # upstream output between block mid points, so the first window
        # does not start from the previous hour's level.
        edges = block_edges(up.durations)
        centres = 0.5 * (edges[:-1] + edges[1:])
        vals = up.block_values("Generator", "generation_sol", uid)
        return float(np.interp(t0, centres, vals))
    # The output of the upstream block holding the start (the block
    # before the window when the start is on a block edge).
    t = t0 - 1e-9 if t0 > 0 else 0.0
    return up.value_at("Generator", "generation_sol", uid, t)


def _apply_snapshot(
    system: dict[str, Any],
    series: dict[tuple[str, int, str], np.ndarray],
    snap: Snapshot,
    cfg: ScedConfig,
    count: int,
) -> None:
    def put(array: str, idx: int, name: str, scalar: Any, meas: float) -> None:
        key = (array, idx, name)
        vals = series.get(key)
        if vals is None:
            base = float(scalar) if isinstance(scalar, (int, float)) else meas
            vals = np.full(count, base)
        err = meas - vals[0]
        vals = vals.copy()
        if cfg.forecast_correction == "persist":
            vals = np.maximum(vals + err, 0.0)
        vals[0] = meas
        series[key] = vals

    demands = system.get("demand_array", []) or []
    dpos = {str(d.get("name", d.get("uid"))): i for i, d in enumerate(demands)}
    for name, mw in snap.demand.items():
        if name not in dpos:
            raise ValueError(f"snapshot: no demand named {name!r}")
        i = dpos[name]
        put("demand_array", i, "lmax", demands[i].get("lmax"), mw)
    gens = system.get("generator_array", []) or []
    gpos = {str(g.get("name", g.get("uid"))): i for i, g in enumerate(gens)}
    profiles = system.get("generator_profile_array", []) or []
    for name, mw in snap.gen_avail.items():
        if name not in gpos:
            raise ValueError(f"snapshot: no generator named {name!r}")
        gen = gens[gpos[name]]
        prof = [
            j
            for j, p in enumerate(profiles)
            if p.get("generator") in (gen.get("name"), gen.get("uid"))
        ]
        if prof:
            cap = _capacity(gen)
            if cap is None:
                raise ValueError(f"snapshot: generator {name!r} has no capacity")
            put("generator_profile_array", prof[0], "profile", None, mw / cap)
        else:
            put("generator_array", gpos[name], "pmax", gen.get("pmax"), mw)


# ── running ──────────────────────────────────────────────────────────


@dataclass(slots=True)
class StepResult:
    """What one solved window returned."""

    status: str
    obj: float
    solve_s: float
    wall_s: float
    ticks: float = math.nan
    dispatch: dict[str, list[float]] = field(default_factory=dict)
    lmp: dict[str, list[float]] = field(default_factory=dict)
    fail: list[float] = field(default_factory=list)
    status_u: dict[str, list[float]] = field(default_factory=dict)
    level: dict[tuple[str, str], list[float]] = field(default_factory=dict)


def solve_step(
    planning: dict[str, Any],
    step_dir: Path,
    gtopt_bin: str,
    extra_args: Sequence[str] = (),
) -> StepResult:
    """Write, solve and read one window."""
    step_dir.mkdir(parents=True, exist_ok=True)
    case_path = step_dir / "sced.json"
    case_path.write_text(json.dumps(planning, indent=1), encoding="utf-8")
    out = step_dir / "out"
    cmd = [gtopt_bin, str(case_path), "-d", str(out), *extra_args]
    tic = time.perf_counter()
    proc = subprocess.run(  # noqa: S603 - argv list, no shell
        cmd, capture_output=True, text=True, check=False
    )
    wall = time.perf_counter() - tic
    (step_dir / "gtopt.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
    status, obj, solve_s, ticks = "error", math.nan, math.nan, math.nan
    sol = out / "solution.csv"
    if proc.returncode == 0 and sol.exists():
        with sol.open(encoding="utf-8", newline="") as fh:
            rows = list(csv.DictReader(fh))
        if rows:
            status = rows[0].get("status_name", "unknown")
            obj = float(rows[0].get("obj_value") or math.nan)
            solve_s = float(rows[0].get("solve_time_s") or math.nan)
            ticks = float(rows[0].get("solve_ticks") or math.nan)
    res = StepResult(status=status, obj=obj, solve_s=solve_s, wall_s=wall)
    if status != "error":
        res.ticks = ticks
    if status != "optimal":
        return res
    grid = TimeGrid.from_planning(planning)
    rr = GtoptResults(out, grid)
    system = planning["system"]

    def per(array: str, cls: str, stream: str) -> dict[str, list[float]]:
        got = {}
        for e in system.get(array, []) or []:
            vals = rr.block_of(cls, stream, int(e["uid"]))[0]
            got[str(e.get("name", e["uid"]))] = [float(v) for v in vals]
        return got

    res.dispatch = per("generator_array", "Generator", "generation_sol")
    res.lmp = per("bus_array", "Bus", "balance_dual")
    res.status_u = per("commitment_array", "Commitment", "status_sol")
    fails = per("demand_array", "Demand", "fail_sol")
    res.fail = [float(sum(v)) for v in zip(*fails.values())] if fails else []
    for array, (cls, lvl, _dual) in STORAGE.items():
        for name, vals in per(array, cls, lvl).items():
            res.level[(cls, name)] = vals
    return res


@dataclass(slots=True)
class DispatchResult:
    """Engine output of one window (the binding interval is index 0).

    ``dispatch`` / ``lmp`` hold the whole window (binding + advisory
    intervals); on a fallback they repeat the last valid binding values.
    ``bands`` are the regulation bands (up, down) [MW] available to the
    AGC around each base point: the ramp room ``RR * interval`` limited
    by ``pmax`` / ``pmin`` of the binding interval (committed units only;
    a headroom proxy until regulation reserves are co-optimised).
    """

    minute: float
    interval_minutes: int
    status: str
    fallback: bool
    recommitted: bool = False
    dispatch: dict[str, list[float]] = field(default_factory=dict)
    lmp: dict[str, list[float]] = field(default_factory=dict)
    bands: dict[str, tuple[float, float]] = field(default_factory=dict)
    level: dict[tuple[str, str], list[float]] = field(default_factory=dict)
    status_u: dict[str, list[float]] = field(default_factory=dict)
    unserved_mw: list[float] = field(default_factory=list)
    obj: float = math.nan
    solve_s: float = math.nan
    wall_s: float = math.nan
    ticks: float = math.nan

    @property
    def base_points(self) -> dict[str, float]:
        """Binding-interval set points [MW]."""
        return {g: v[0] for g, v in self.dispatch.items() if v}

    @property
    def prices(self) -> dict[str, float]:
        """Binding-interval LMPs [$/MWh]."""
        return {b: v[0] for b, v in self.lmp.items() if v}

    def to_json(self) -> dict[str, Any]:
        """The JSON object of the result (schema in the design doc)."""
        return {
            "minute": self.minute,
            "interval_minutes": self.interval_minutes,
            "status": self.status,
            "fallback": self.fallback,
            "recommitted": self.recommitted,
            "base_points": self.base_points,
            "bands": {g: {"up": u, "down": d} for g, (u, d) in self.bands.items()},
            "lmp": self.prices,
            "advisory": {"dispatch": self.dispatch, "lmp": self.lmp},
            "storage": {f"{c}:{n}": v[0] for (c, n), v in self.level.items() if v},
            "unserved_mw": self.unserved_mw[0] if self.unserved_mw else 0.0,
            "objective": self.obj,
            "solve_s": self.solve_s,
            "wall_s": self.wall_s,
            "ticks": self.ticks,
        }


def _first(value: Any, default: float) -> float:
    """Value of a (possibly scheduled) field at the first block."""
    while isinstance(value, list):
        if not value:
            return default
        value = value[0]
    return float(value) if isinstance(value, (int, float)) else default


def regulation_bands(
    planning: dict[str, Any], base: dict[str, float], minutes: int
) -> dict[str, tuple[float, float]]:
    """Ramp-room bands (up, down) of the committed units around ``base``."""
    system = planning["system"]
    gens = _by_name(system.get("generator_array", []) or [])
    out = {}
    for c in system.get("commitment_array", []) or []:
        gen = _resolve_gen(system, c.get("generator"))
        if gen is None:
            continue
        name = str(gen.get("name", gen.get("uid")))
        if _first(c.get("fixed_status"), 1.0) < 0.5 or name not in base:
            out[name] = (0.0, 0.0)
            continue
        pmax = _first(gens[name].get("pmax", gens[name].get("capacity")), math.inf)
        pmin = _first(c.get("pmin"), 0.0)
        ru = _first(c.get("ramp_up"), math.inf) / 60.0 * minutes
        rd = _first(c.get("ramp_down"), math.inf) / 60.0 * minutes
        p = base[name]
        out[name] = (max(0.0, min(ru, pmax - p)), max(0.0, min(rd, p - pmin)))
    return out


class ScedEngine:
    """The 1..60-min dispatch engine: one call per window.

    ``dispatch(minute, snapshot)`` builds the window at ``minute`` from the
    upstream case, the carried binding state and the snapshot, solves it
    and returns a :class:`DispatchResult`.  State carried between calls:
    the binding outputs / status / storage levels and the warm-start
    basis file; everything else comes with each call.
    """

    def __init__(
        self, up: Upstream, cfg: ScedConfig, work_dir: Path, gtopt_bin: str
    ) -> None:
        """Bind the upstream case, options, scratch dir and solver."""
        self.up = up
        self.cfg = cfg
        self.work_dir = Path(work_dir)
        self.gtopt_bin = gtopt_bin
        self.state = State()
        self.calls = 0
        self.extra = list(cfg.extra_args) + warm_basis_args(
            self.work_dir, cfg.warm_basis
        )
        self.last: DispatchResult | None = None

    def dispatch(self, minute: float, snap: Snapshot | None = None) -> DispatchResult:
        """Solve the window starting at ``minute``.

        With ``recommit_on_shortfall`` a window that is not optimal or
        leaves more than ``shortfall_mw`` unserved in its binding
        intervals is re-solved as a MIP with the fast-start units free
        (``recommit = fast``); their decided status then overrides the
        upstream schedule for the following windows.
        """
        cfg = self.cfg
        out = self._solve(cfg, minute, snap, "")
        if cfg.recommit == "off" and cfg.recommit_on_shortfall:
            short = max(out.unserved_mw[: cfg.binding], default=0.0)
            if out.fallback or short > cfg.shortfall_mw:
                logger.info(
                    "minute %g: shortfall %.3g MW -> re-commitment", minute, short
                )
                mip_cfg = replace(cfg, recommit="fast", warm_basis=False)
                mip = self._solve(mip_cfg, minute, snap, "_recommit", keep=False)
                if not mip.fallback:
                    mip.recommitted = True
                    self._record_plan(mip_cfg, minute, mip)
                    out = mip
        self._carry(out)
        return out

    def _record_plan(self, cfg: ScedConfig, minute: float, res: DispatchResult) -> None:
        grid = IntervalGrid(
            minute, cfg.interval_minutes, cfg.horizon, cfg.far_minutes, cfg.far_count
        )
        starts = grid.starts_hours()
        ends = starts + grid.durations_hours()
        system = self.up.case.planning.get("system", {})
        for c in system.get("commitment_array", []) or []:
            name = str(c.get("name", c.get("uid")))
            if is_free_unit(c, cfg) and name in res.status_u:
                self.state.plan[name] = [
                    (float(a), float(b), float(round(u)))
                    for a, b, u in zip(starts, ends, res.status_u[name], strict=True)
                ]

    def _solve(
        self,
        cfg: ScedConfig,
        minute: float,
        snap: Snapshot | None,
        tag: str,
        keep: bool = True,
    ) -> DispatchResult:
        grid = IntervalGrid(
            minute, cfg.interval_minutes, cfg.horizon, cfg.far_minutes, cfg.far_count
        )
        planning = build_step(self.up, cfg, grid, self.state, snap)
        extra = self.extra if keep else list(cfg.extra_args)
        res = solve_step(
            planning,
            # A re-commitment shares the index of its LP window.
            self.work_dir / f"step_{self.calls - (0 if keep else 1):05d}{tag}",
            self.gtopt_bin,
            extra,
        )
        if keep:
            self.calls += 1
        fallback = res.status != "optimal"
        out = DispatchResult(
            minute=minute,
            interval_minutes=cfg.interval_minutes,
            status=res.status,
            fallback=fallback,
            obj=res.obj,
            solve_s=res.solve_s,
            wall_s=res.wall_s,
            ticks=res.ticks,
        )
        n = grid.total
        if fallback:
            logger.warning(
                "window at minute %g: %s -- holding the last set points",
                minute,
                res.status,
            )
            prev = self.last
            # The last applied set points: the end of the previous binding
            # intervals (the carried state), else the upstream start.
            hold = dict(self.state.power)
            if not hold and prev is not None:
                hold = prev.base_points
            out.dispatch = {g: [v] * n for g, v in hold.items()}
            out.lmp = {b: [v] * n for b, v in (prev.prices if prev else {}).items()}
            out.bands = {g: (0.0, 0.0) for g in hold}
        else:
            out.dispatch = res.dispatch
            out.lmp = res.lmp
            out.level = res.level
            out.unserved_mw = res.fail
            out.status_u = res.status_u
            out.bands = regulation_bands(
                planning, out.base_points, cfg.interval_minutes
            )
        return out

    def _carry(self, out: DispatchResult) -> None:
        cfg = self.cfg
        last = cfg.binding - 1
        if not out.fallback:
            for c, vals in out.status_u.items():
                self.state.status[c] = float(round(vals[last]))
            for key, vals in out.level.items():
                self.state.level[key] = vals[last]
        self.state.power.update(
            {g: v[min(last, len(v) - 1)] for g, v in out.dispatch.items() if v}
        )
        self.last = out


def run(
    up: Upstream,
    cfg: ScedConfig,
    work_dir: Path,
    gtopt_bin: str,
    source: SnapshotSource | None = None,
) -> dict[str, list[dict[str, Any]]]:
    """Roll ``cfg.steps`` windows; return the binding-interval tables."""
    engine = ScedEngine(up, cfg, work_dir, gtopt_bin)
    tables: dict[str, list[dict[str, Any]]] = {
        "intervals": [],
        "dispatch": [],
        "lmp": [],
        "storage": [],
    }
    minute = cfg.start_minute
    for step in range(cfg.steps):
        snap = source.at(minute) if source is not None else None
        res = engine.dispatch(minute, snap)
        for k in range(cfg.binding):
            t = minute + k * cfg.interval_minutes
            tables["intervals"].append(
                {
                    "step": step,
                    "minute": t,
                    "status": res.status,
                    "fallback": int(res.fallback),
                    "recommitted": int(res.recommitted),
                    "window_obj": res.obj,
                    "solve_s": res.solve_s,
                    "ticks": res.ticks,
                    "wall_s": res.wall_s,
                    "fail_mw": res.unserved_mw[k] if res.unserved_mw else 0.0,
                }
            )
            for g, mw in sorted(res.dispatch.items()):
                tables["dispatch"].append({"minute": t, "generator": g, "mw": mw[k]})
            for b, price in sorted(res.lmp.items()):
                tables["lmp"].append({"minute": t, "bus": b, "lmp": price[k]})
            for (cls, name), vals in sorted(res.level.items()):
                tables["storage"].append(
                    {"minute": t, "class": cls, "name": name, "level": vals[k]}
                )
        minute += cfg.binding * cfg.interval_minutes
    return tables


def warm_basis_args(work_dir: Path, enabled: bool) -> list[str]:
    """gtopt ``--set`` flags of the rolling basis warm start.

    The first window solves cold and saves its basis; every later window
    loads the previous one, re-optimises with the dual simplex and saves
    its own (``root_basis_cache_refresh``).  The window LPs share one
    structure, so the basis stays valid; CPLEX only (other solvers
    ignore the flags and solve cold).
    """
    if not enabled:
        return []
    work_dir.mkdir(parents=True, exist_ok=True)
    path = (work_dir / "rolling_basis.bin").resolve()
    path.unlink(missing_ok=True)
    pre = "monolithic_options.mip_start."
    return [
        "--set",
        f"{pre}root_basis_cache_file={path}",
        "--set",
        f"{pre}root_basis_cache_refresh=true",
        "--set",
        f"{pre}root_basis_cache_algorithm=dual",
    ]


def write_tables(tables: dict[str, list[dict[str, Any]]], out_dir: Path) -> list[Path]:
    """Write each table as ``<out_dir>/<name>.csv``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    paths = []
    for name, rows in tables.items():
        path = out_dir / f"{name}.csv"
        with path.open("w", encoding="utf-8", newline="") as fh:
            if rows:
                writer = csv.DictWriter(fh, fieldnames=list(rows[0]))
                writer.writeheader()
                writer.writerows(rows)
        paths.append(path)
    return paths


def read_ramps(
    path: str | Path, unit: str = "mw_per_min"
) -> dict[str, tuple[float, float]]:
    """Ramp CSV ``name,ramp_up,ramp_down`` (MW/min, or MW/h with ``unit``)."""
    if unit not in ("mw_per_min", "mw_per_h"):
        raise ValueError("ramp unit must be mw_per_min | mw_per_h")
    scale = 1.0 if unit == "mw_per_min" else 1.0 / 60.0
    out = {}
    with Path(path).open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            ru = float(row["ramp_up"]) * scale
            rd_text = (row.get("ramp_down") or "").strip()
            rd = float(rd_text) * scale if rd_text else ru
            out[row["name"].strip()] = (ru, rd)
    return out
