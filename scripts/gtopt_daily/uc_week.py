# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily uc``: the PCP week as ONE unit-commitment MIP from the SDDP.

Step 2 of the daily case (step 1 is the LP cascade SDDP that saves its
cuts).  From the built case and the finished SDDP results it writes the
weekly UC sub-case and, with ``--run``, solves it:

1. **week sub-case** -- phase 0 only (one stage of 168 hourly blocks with
   ``build --phase0-stages week``), monolithic, phase 0 integer, the
   case's end-of-horizon FutureCost replaced by the SDDP cuts of phase 0
   (:func:`run_gtopt._stage.make_mip_case`, ``gtopt-cuts transform
   --role boundary``), ``model_options.skip_commitment = false``;
2. **one hydrology** (``--uc-hydrology N``, the PLP hydrology number;
   default the last one of the case, the most recent year, closest to
   the PCP data; any other with the option) -- that scenario alone,
   probability 1, in its own scene.  Phase 0 is deterministic (the
   builder writes the scenario mean of the phase-0 inflows into every
   scenario), so every hydrology solves the same week;
3. **boundary cuts** -- every scene's cuts on that scene
   (``FutureCost.mode = combined``) with the dominated ones dropped by
   gtopt at load (``cut_filter = dominated``); round-off coefficients are
   filtered by gtopt as well (``lp_matrix_options.cut_coeff_raw_rel_eps``).
   ``cut_scale`` is derived from the cut manifest: none for cuts at unit
   probability (gtopt since cut schema v5), ``1/p`` for older files whose
   rows carry the source scene probability ``p`` (18 for 18 equiprobable
   scenes);
4. **free batteries** -- user constraints that pin one battery's charge or
   discharge to a constant (``1 * battery("B").discharge = 12.5``, the
   operator's fixed programs) are deactivated (``--uc-battery-schedules``);
5. **no integer storage / lines** -- battery ``commitment`` /
   ``exclusive_charge_discharge`` / ``mode_binary``, line ``switchable``
   and ``model_options.battery_mode_binary`` set to false
   (``--uc-storage-integers``);
6. **solver defaults** of the validated daily UC (CPLEX, MIP start,
   barrier, relaxation without crossover, no vertex polish, 1 % gap,
   1e-6 tolerances, 18 threads) written to the case options and repeated
   as ``--set`` arguments in ``uc_<tag>/gtopt_args.txt``;
7. **losses** -- ``--uc-losses lossy`` (default), ``lossless`` or
   ``both`` (one run each, ``uc_<tag>/results_<variant>``);
8. **lossless seed** (``--uc-seed-lossless``, default off) -- the lossy
   MIP start is seeded with the commitment statuses of the lossless
   solution (``monolithic_options.mip_start.seed_solution_file``,
   ``uc_<tag>/seed_from_lossless.csv``, :func:`build_lossless_seed`);
   with ``both`` the lossless variant runs first.
"""

from __future__ import annotations

import csv
import json
import logging
import os
import re
import subprocess
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from gtopt_cuts.manifest import load_manifest
from gtopt_cuts.splice import folded_scene_factors
from gtopt_shared.future_cost import BOUNDARY_CUT_FILTERS, BOUNDARY_CUTS_MODES
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.json_input import load_json
from gtopt_shared.output_reader import read_stream
from run_gtopt._stage import (
    CUT_CSV,
    StageError,
    check_cuts_from,
    find_cut_file,
    contingency_off_notes,
    make_mip_case,
    mip_param_file,
    read_stage_manifest,
    sha256_file,
    solver_set_args,
    transform_boundary,
)

_LOG = logging.getLogger(__name__)

#: Default sub-case tag: ``uc_<tag>.json`` and ``uc_<tag>/``.
DEFAULT_TAG = "week"
#: ``--uc-losses`` choices; ``both`` runs lossy then lossless (lossless
#: first with the lossless seed).
UC_LOSSES = ("lossy", "lossless", "both")
#: Seed CSV of the lossy run, built from the lossless solution.
SEED_FILE = "seed_from_lossless.csv"
#: gtopt option that reads the seed.
SEED_OPTION = "monolithic_options.mip_start.seed_solution_file"
#: Header of the seed CSV written from a lossless run: commitment-keyed
#: rows (gtopt ``load_seed_commitment``; a configuration's y included).
SEED_COLUMNS = ("commitment_uid", "block_uid", "u")
#: Key columns gtopt accepts in a seed CSV (at least one, both may mix).
SEED_KEY_COLUMNS = ("generator_uid", "commitment_uid")
#: The commitment status stream of a gtopt output directory.
_STATUS_STREAM = "Commitment/status_sol"
#: ``--uc-battery-schedules``: ``free`` deactivates fixed battery programs.
BATTERY_SCHEDULE_MODES = ("free", "keep")
#: ``--uc-storage-integers``: ``off`` removes battery / line binaries.
STORAGE_INTEGER_MODES = ("off", "keep")
#: Default boundary mode / cut filter of the UC week (settled).
DEFAULT_BOUNDARY_MODE = "combined"
DEFAULT_CUT_FILTER = "dominated"
#: Cut-file sharing of each boundary mode (``combined`` broadcasts).
_SHARING = {"combined": "shared", "average": "shared"}

#: A fixed battery program: one battery rate term against a constant.
_BATTERY_PROGRAM_RE = re.compile(
    r'^\s*1\s*\*\s*battery\("[^"]+"\)\.(charge|discharge)\s*(<=|>=|=)\s*'
    r"[-0-9.eE+]+\s*$"
)
#: Battery / line fields that create integer columns.
_BATTERY_INTEGER_FIELDS = ("commitment", "exclusive_charge_discharge", "mode_binary")
_LINE_INTEGER_FIELDS = ("switchable",)


@dataclass
class UcSolverOptions:  # pylint: disable=too-many-instance-attributes
    """Solver defaults of the weekly UC MIP (the validated daily run).

    The MIP-start relaxation skips crossover, and so does the final cold
    fixed-integer LP (``solver_options.mip_polish_crossover = none``): on
    the 168 h lossy p18 week it took 67 s instead of 424 s, objective
    within 2.1 USD, bus marginal costs within 0.03 USD/MWh.
    ``polish_crossover = ""`` leaves the option unset (the case's
    barrier + crossover).
    """

    solver: str = "cplex"
    threads: int = 18
    algorithm: str = "barrier"
    mip_lp_algorithm: str = "barrier"
    mip_gap: float = 0.01
    optimal_eps: float = 1e-6
    feasible_eps: float = 1e-6
    mip_start: bool = True
    relax_crossover: str = "none"
    polish_crossover: str = "none"
    polish_vertex: bool = False


@dataclass
class UcWeekOptions:  # pylint: disable=too-many-instance-attributes
    """Options of :func:`prepare_uc_week`."""

    hydrology: int | None = None
    tag: str = DEFAULT_TAG
    losses: str = "lossy"
    level: str | None = None
    cuts: Path | None = None
    force: bool = False
    boundary_mode: str = DEFAULT_BOUNDARY_MODE
    cut_filter: str = DEFAULT_CUT_FILTER
    #: None = derived from the cut manifest (:func:`derive_cut_scale`).
    cut_scale: float | None = None
    battery_schedules: str = "free"
    storage_integers: str = "off"
    solver: UcSolverOptions = field(default_factory=UcSolverOptions)
    #: Seed the lossy MIP start with the lossless commitment statuses.
    seed_lossless: bool = False
    #: Seed of the lossy run (``--uc-seed``): a seed CSV, or a lossless
    #: results directory (default: ``uc_<tag>/results_lossless``).
    seed: Path | None = None

    @property
    def seeded(self) -> bool:
        """True when the lossy run gets a commitment seed."""
        return self.seed_lossless or self.seed is not None


@dataclass
class UcWeekRun:
    """A prepared UC week: files and the gtopt command per loss variant."""

    case_dir: Path
    staged_json: Path
    uc_dir: Path
    gtopt_args: list[str]
    variants: dict[str, list[str]]
    info: dict[str, Any]
    #: Seed CSV to build from ``results_lossless`` after the lossless run
    #: (``--uc-seed-lossless --uc-losses both``); None = nothing to build.
    seed_pending: Path | None = None


# ---------------------------------------------------------------------------
# steps (each on the planning dict, testable alone)
# ---------------------------------------------------------------------------


def select_hydrology(
    data: dict[str, Any], hydrology: int | None = None
) -> dict[str, Any]:
    """Keep only the scenario of *hydrology* (probability 1) in its own scene.

    *hydrology* is the scenario's ``hydrology`` number (the PLP hydrology,
    e.g. 67), not its uid.  ``None`` = the last (highest) hydrology of the
    case: the most recent year of the PLP set, the one closest to the PCP
    data.
    """
    sim = data.setdefault("simulation", {})
    scenarios = sim.get("scenario_array") or []
    numbers = [s.get("hydrology") for s in scenarios]
    known = [int(h) for h in numbers if h is not None]
    if not known:
        raise ValueError("the case scenarios carry no 'hydrology' number")
    chosen = max(known) if hydrology is None else hydrology
    idx = next(
        (i for i, h in enumerate(numbers) if h is not None and int(h) == chosen),
        None,
    )
    if idx is None:
        raise ValueError(
            f"--uc-hydrology {chosen}: no scenario with that hydrology "
            f"(hydrologies: {sorted(known)})"
        )
    scenes = sim.get("scene_array") or [{"uid": 1, "first_scenario": 0}]
    scene = None
    for sc in scenes:
        first = int(sc.get("first_scenario", 0))
        count = int(sc.get("count_scenario", len(scenarios) - first))
        if first <= idx < first + count:
            scene = sc
            break
    if scene is None:
        raise ValueError(f"hydrology {chosen} belongs to no scene")
    sim["scenario_array"] = [dict(scenarios[idx], probability_factor=1.0)]
    sim["scene_array"] = [dict(scene, first_scenario=0, count_scenario=1)]
    return {
        "scenario_uid": int(scenarios[idx].get("uid", idx + 1)),
        "scene_uid": int(scene.get("uid", 1)),
        "hydrology": chosen,
        "hydrology_default": hydrology is None,
        "scenarios_dropped": len(scenarios) - 1,
    }


def free_battery_schedules(system: dict[str, Any]) -> list[str]:
    """Deactivate the fixed battery programs; returns their names."""
    names: list[str] = []
    for uc in system.get("user_constraint_array") or []:
        if uc.get("active", True) is False or "rhs" not in uc:
            continue
        if _BATTERY_PROGRAM_RE.match(str(uc.get("expression", ""))):
            uc["active"] = False
            names.append(str(uc.get("name")))
    return sorted(names)


def drop_storage_integers(
    system: dict[str, Any], model_options: dict[str, Any]
) -> list[str]:
    """Set the battery / line integer switches to false; returns what changed."""
    changed: list[str] = []
    for key, cls, fields in (
        ("battery_array", "battery", _BATTERY_INTEGER_FIELDS),
        ("line_array", "line", _LINE_INTEGER_FIELDS),
    ):
        for el in system.get(key) or []:
            for f in fields:
                if el.get(f) is True:
                    el[f] = False
                    changed.append(f"{cls}:{el.get('name')}.{f}")
    if model_options.get("battery_mode_binary") is True:
        model_options["battery_mode_binary"] = False
        changed.append("model_options.battery_mode_binary")
    return changed


def derive_cut_scale(cut_file: Path) -> tuple[float | None, str]:
    """``cut_scale`` of the SDDP cut file and why (None = no scaling).

    gtopt writes optimality cuts at unit probability since cut schema v5
    (``probability_folded = false``) and weighs them at load by the
    scene's probability in the reading run (1 here).  Older files carry
    the source scene probability p: the factor is 1/p (the automatic
    splice factor, :func:`gtopt_cuts.splice.folded_scene_factors`); one
    factor needs equiprobable scenes.
    """
    loaded = load_manifest(cut_file)
    if loaded is None:
        return None, f"{cut_file.name}: no manifest, cuts taken at unit probability"
    factors = folded_scene_factors(loaded[0])
    if not factors:
        return None, "cuts at unit probability (no cut_scale)"
    values = sorted(set(factors.values()))
    if values[-1] - values[0] > 1e-9 * values[-1]:
        raise ValueError(
            f"{cut_file}: probability-folded cuts with unequal scene "
            f"probabilities (factors {values}): pass --uc-cut-scale"
        )
    return values[0], (
        f"probability-folded cuts (older gtopt): cut_scale = 1/p = "
        f"{values[0]:.12g} on {len(factors)} scenes"
    )


def apply_solver_options(opts: dict[str, Any], so: UcSolverOptions) -> list[str]:
    """Write the UC solver defaults into *opts*; returns the gtopt args.

    The values go into the case options and again as ``--set`` arguments
    (``solver_options`` fields a planning JSON did not carry before the
    planning-file merge, see :func:`run_gtopt._stage.solver_set_args`).
    """
    sol = opts.setdefault("solver_options", {})
    sol.update(
        {
            "algorithm": so.algorithm,
            "threads": so.threads,
            "mip_lp_algorithm": so.mip_lp_algorithm,
            "mip_gap": so.mip_gap,
            "optimal_eps": so.optimal_eps,
            "feasible_eps": so.feasible_eps,
        }
    )
    if so.polish_crossover:
        sol["mip_polish_crossover"] = so.polish_crossover
    ms = opts.setdefault("monolithic_options", {}).setdefault("mip_start", {})
    ms["enabled"] = so.mip_start
    ms.setdefault("relax", {}).setdefault("solver_options", {})["crossover"] = (
        so.relax_crossover
    )
    ms.setdefault("dive", {})["polish_vertex"] = so.polish_vertex
    args = ["--solver", so.solver]
    if so.mip_start:
        args.append("--mip-start")
    args += solver_set_args(opts)
    for key in ("mip_lp_algorithm", "mip_gap", "optimal_eps", "feasible_eps"):
        args += ["--set", f"solver_options.{key}={sol[key]}"]
    if so.polish_crossover:
        args += [
            "--set",
            f"solver_options.mip_polish_crossover={so.polish_crossover}",
        ]
    args += [
        "--set",
        "monolithic_options.mip_start.relax.solver_options.crossover="
        f"{so.relax_crossover}",
        "--set",
        "monolithic_options.mip_start.dive.polish_vertex="
        f"{str(so.polish_vertex).lower()}",
    ]
    return args


def uc_summary(data: dict[str, Any]) -> dict[str, Any]:
    """Size of the UC week: stages, blocks, cells, commitments, integers."""
    sim = data.get("simulation") or {}
    sysd = data.get("system") or {}
    blocks = sim.get("block_array") or []
    commits = sysd.get("commitment_array") or []
    cells = {b.get("commitment_cell") for b in blocks} - {None}
    return {
        "stages": len(sim.get("stage_array") or []),
        "blocks": len(blocks),
        "commitment_cells": len(cells),
        "commitments": len(commits),
        "commitments_with_members": sum(1 for c in commits if c.get("members")),
        "commitments_integer": sum(1 for c in commits if not c.get("relax")),
        "battery_integer": sum(
            1
            for b in sysd.get("battery_array") or []
            if any(b.get(f) is True for f in _BATTERY_INTEGER_FIELDS)
        ),
    }


# ---------------------------------------------------------------------------
# lossless commitment seed of the lossy run
# ---------------------------------------------------------------------------


def seed_commitments(
    data: dict[str, Any],
) -> tuple[dict[int, str], dict[str, list[str]]]:
    """Commitments a seed can express: commitment uid -> name.

    The seed is keyed by commitment uid (``commitment_uid,block_uid,u``):
    gtopt seeds that commitment's own integer status -- for a
    configuration commitment (``Commitment.members``) its y, never the
    continuous member shares.  ``Commitment/status_sol`` is keyed by the
    same uid, so every integer commitment is seedable: plain ones,
    configurations, battery modes and demand targets.  Not seedable, by
    reason (the second value, commitment names):

    * ``relaxed`` -- ``relax = true``: no integer status to seed;
    * ``no_uid`` -- the commitment has no integer uid.
    """
    system = data.get("system") or {}
    skipped: dict[str, list[str]] = {}
    seedable: dict[int, str] = {}
    for c in system.get("commitment_array") or []:
        uid = c.get("uid")
        name = str(c.get("name", uid))
        if not isinstance(uid, int) or isinstance(uid, bool):
            reason = "no_uid"
        elif c.get("relax") is True:
            reason = "relaxed"
        else:
            seedable[uid] = name
            continue
        skipped.setdefault(reason, []).append(name)
    return seedable, {k: sorted(v) for k, v in sorted(skipped.items())}


def build_lossless_seed(
    results_dir: Path, data: dict[str, Any], seed_csv: Path
) -> dict[str, Any]:
    """Write *seed_csv* from the commitment statuses of *results_dir*.

    *results_dir* is the output of the lossless UC week on the same
    staged case (*data*): ``Commitment/status_sol`` holds one row per
    commitment period, keyed by the commitment uid and the period's first
    block (a ``Block.commitment_cell`` period holds the blocks of its
    cell) -- exactly the ``commitment_uid,block_uid`` key gtopt's seed rule
    matches.  Each status is written as 0/1 (``u >= 0.5``).  Status rows
    of uids that are no integer commitment of the case (the synthetic
    member shares of a configuration, relaxed commitments) are left out.
    Returns the seed report for ``uc_info.json``.
    """
    if not (results_dir / "solution.csv").is_file():
        raise ValueError(
            f"no lossless solution in {results_dir} (no solution.csv): run "
            "--uc-losses lossless (or both) first, or pass --uc-seed"
        )
    seedable, skipped = seed_commitments(data)
    table = read_stream(
        results_dir, _STATUS_STREAM, columns=("scenario", "block", "uid", "value")
    )
    statuses: dict[tuple[int, int], int] = {}
    unmatched: set[int] = set()
    if table is not None:
        scenarios = set(table.column("scenario").to_pylist())
        if len(scenarios) > 1:
            raise ValueError(
                f"{results_dir}: commitment statuses of {len(scenarios)} "
                "scenarios; the seed takes one"
            )
        for block, uid, value in zip(
            table.column("block").to_pylist(),
            table.column("uid").to_pylist(),
            table.column("value").to_pylist(),
            strict=True,
        ):
            if uid not in seedable:
                unmatched.add(uid)
            elif value is not None:
                statuses[(uid, block)] = 1 if value >= 0.5 else 0
    seed_csv.parent.mkdir(parents=True, exist_ok=True)
    with open(seed_csv, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(SEED_COLUMNS)
        writer.writerows((c, b, u) for (c, b), u in sorted(statuses.items()))
    seeded = sorted({c for c, _ in statuses})
    return {
        "file": str(seed_csv),
        "source": str(results_dir),
        "rows": len(statuses),
        "units_seeded": len(seeded),
        "commitments_seeded": seeded,
        "blocks": len({b for _, b in statuses}),
        "units_on": sum(statuses.values()),
        "commitments_not_seeded": skipped,
        "units_not_seeded": sum(len(v) for v in skipped.values()),
        "status_uids_not_seeded": sorted(unmatched),
    }


def _given_seed_report(seed_csv: Path) -> dict[str, Any]:
    """Report of a seed CSV given with ``--uc-seed`` (header checked).

    Both gtopt forms are accepted: ``generator_uid,block_uid,u``,
    ``commitment_uid,block_uid,u`` or both key columns in one file (an
    empty cell means the other key; a row with both is commitment-keyed).
    """
    with open(seed_csv, encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        header = set(reader.fieldnames or [])
        keys = [k for k in SEED_KEY_COLUMNS if k in header]
        missing = {"block_uid", "u"} - header
        if missing or not keys:
            raise ValueError(
                f"--uc-seed {seed_csv}: not a seed CSV (missing columns "
                f"{sorted(missing) if missing else ' or '.join(SEED_KEY_COLUMNS)}; "
                "header generator_uid,block_uid,u or "
                f"{','.join(SEED_COLUMNS)})"
            )
        rows = list(reader)
    units: set[tuple[str, str]] = set()
    for r in rows:
        if r.get("commitment_uid"):
            units.add(("commitment", r["commitment_uid"]))
        elif r.get("generator_uid"):
            units.add(("generator", r["generator_uid"]))
    return {
        "file": str(seed_csv),
        "source": "given (--uc-seed)",
        "rows": len(rows),
        "units_seeded": len(units),
    }


def _lossy_seed(
    opts: UcWeekOptions, uc_dir: Path, data: dict[str, Any]
) -> tuple[Path, dict[str, Any]]:
    """Seed CSV of a ``--uc-losses lossy`` run and its report."""
    seed_csv = uc_dir / SEED_FILE
    if opts.seed is None:
        return seed_csv, build_lossless_seed(
            uc_dir / "results_lossless", data, seed_csv
        )
    given = opts.seed.resolve()
    if given.is_dir():
        return seed_csv, build_lossless_seed(given, data, seed_csv)
    if not given.is_file():
        raise ValueError(f"--uc-seed {opts.seed} not found")
    return given, _given_seed_report(given)


def _write_info(uc_dir: Path, info: dict[str, Any]) -> None:
    with open(uc_dir / "uc_info.json", "w", encoding="utf-8") as fh:
        json.dump(info, fh, indent=1, default=str)
        fh.write("\n")


# ---------------------------------------------------------------------------
# preparation and run
# ---------------------------------------------------------------------------


def _check(opts: UcWeekOptions) -> None:
    for name, value, allowed in (
        ("--uc-losses", opts.losses, UC_LOSSES),
        ("--uc-boundary-mode", opts.boundary_mode, BOUNDARY_CUTS_MODES),
        ("--uc-cut-filter", opts.cut_filter, BOUNDARY_CUT_FILTERS),
        ("--uc-battery-schedules", opts.battery_schedules, BATTERY_SCHEDULE_MODES),
        ("--uc-storage-integers", opts.storage_integers, STORAGE_INTEGER_MODES),
    ):
        if value not in allowed:
            raise ValueError(f"{name} {value!r} not in {allowed}")
    if opts.cut_scale is not None and opts.cut_scale <= 0.0:
        raise ValueError(f"--uc-cut-scale {opts.cut_scale} must be > 0")
    if not opts.seeded:
        return
    if opts.losses == "lossless":
        raise ValueError(
            "--uc-seed-lossless seeds the lossy run: use --uc-losses lossy or both"
        )
    if not opts.solver.mip_start:
        raise ValueError("--uc-seed-lossless needs the MIP start (--uc-mip-start)")
    if opts.losses == "both" and opts.seed is not None:
        raise ValueError(
            "--uc-seed with --uc-losses both: the seed is the lossless run of "
            "this call; drop --uc-seed"
        )


def last_level_with_cuts(sddp_results: Path, data: dict[str, Any]) -> str | None:
    """The last cascade level of *data* with ``cuts/<level>/sddp_cuts.csv``.

    A cascade run straight through gtopt (not ``run_gtopt --stage sddp``)
    writes each level's text cuts under ``cuts/<level name>/``; the UC
    week takes the last level that ran (the inactive MIP level has none).
    """
    levels = ((data.get("options") or {}).get("cascade_options") or {}).get(
        "level_array"
    ) or []
    for lvl in reversed(levels):
        name = lvl.get("name")
        if name and (sddp_results / "cuts" / str(name) / CUT_CSV).is_file():
            return str(name)
    return None


def _cut_file(
    case_json: Path, sddp_results: Path, opts: UcWeekOptions, data: dict[str, Any]
) -> tuple[Path, list[str]]:
    """The SDDP text cut file (guarded by the stage manifest when present)."""
    if opts.cuts is not None:
        if not opts.cuts.is_file():
            raise FileNotFoundError(f"--uc-cuts {opts.cuts} not found")
        return opts.cuts, [f"cut file given: {opts.cuts}"]
    if read_stage_manifest(sddp_results) is not None:
        cut, _, warnings = check_cuts_from(
            sddp_results, sha256_file(case_json), opts.level, force=opts.force
        )
        return cut, warnings
    notes = [f"{sddp_results}: no stage manifest, the cut file is not guarded"]
    level = opts.level
    if level is None and not (sddp_results / "cuts" / CUT_CSV).is_file():
        level = last_level_with_cuts(sddp_results, data)
        if level is not None:
            notes.append(f"cuts of the last cascade level with cuts: {level}")
    return find_cut_file(sddp_results, level), notes


def _variants(losses: str, seeded: bool = False) -> list[str]:
    """Loss variants in run order (lossless first when it seeds lossy)."""
    if losses != "both":
        return [losses]
    return ["lossless", "lossy"] if seeded else ["lossy", "lossless"]


def prepare_uc_week(  # pylint: disable=too-many-locals
    case_json: Path, sddp_results: Path, opts: UcWeekOptions
) -> UcWeekRun:
    """Write ``uc_<tag>.json`` and ``uc_<tag>/`` next to *case_json*."""
    _check(opts)
    case_json = case_json.resolve()
    case_dir = case_json.parent
    data = load_case_planning(case_json)
    if not isinstance(data, dict):
        raise ValueError(f"{case_json}: not a planning JSON object")
    try:
        cut, notes = _cut_file(case_json, sddp_results.resolve(), opts, data)
    except StageError as exc:
        raise ValueError(str(exc)) from exc
    uc_dir = case_dir / f"uc_{opts.tag}"
    uc_dir.mkdir(parents=True, exist_ok=True)
    param = None
    if opts.solver.solver.lower() == "cplex":
        param = mip_param_file(
            case_dir,
            str((data.get("options") or {}).get("input_directory", ".")),
            uc_dir / "cplex.prm",
        )
    boundary = uc_dir / "boundary_cuts.csv"
    try:
        out, info = make_mip_case(
            data,
            boundary,
            cut_sharing=_SHARING.get(opts.boundary_mode, "per_scene"),
            param_file=param,
            solver_options="sddp",
            boundary_mode=opts.boundary_mode,
            cut_filter=opts.cut_filter,
        )
    except StageError as exc:
        raise ValueError(str(exc)) from exc
    o = out["options"]
    mo = o.setdefault("model_options", {})
    mo["skip_commitment"] = False
    # The UC week IS the integer phase 0: a case whose every cascade level
    # relaxes all phases (no MIP level) hands make_mip_case the last level's
    # ``continuous_phases = "all"``, which would solve the LP relaxation.
    info["continuous_phases_dropped"] = mo.pop("continuous_phases", None)
    variants = _variants(opts.losses, opts.seeded)
    mo["lossless"] = variants[0] == "lossless"
    o["output_directory"] = str(uc_dir / f"results_{variants[0]}")
    notes += contingency_off_notes(out)
    info["hydrology"] = select_hydrology(out, opts.hydrology)
    system = out.setdefault("system", {})
    info["battery_programs_freed"] = (
        free_battery_schedules(system) if opts.battery_schedules == "free" else []
    )
    info["storage_integers_dropped"] = (
        drop_storage_integers(system, mo) if opts.storage_integers == "off" else []
    )
    scale, scale_note = (
        (opts.cut_scale, "--uc-cut-scale given")
        if opts.cut_scale is not None
        else derive_cut_scale(cut)
    )
    fc = system["future_cost_array"][0]
    if scale is not None and scale != 1.0:
        fc["cut_scale"] = scale
    info["cut_scale"] = {"value": scale, "why": scale_note}
    gtopt_args = apply_solver_options(o, opts.solver)
    staged = case_dir / f"uc_{opts.tag}.json"
    with open(staged, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=1)
        fh.write("\n")
    try:
        rc = transform_boundary(cut, staged, int(info["phase_uid"]), boundary)
    except StageError as exc:
        raise ValueError(str(exc)) from exc
    if rc != 0 or not boundary.is_file():
        raise ValueError(f"gtopt-cuts transform failed (rc {rc}) on {cut}")
    commands = {
        v: [
            str(staged),
            *gtopt_args,
            "--set",
            f"model_options.lossless={str(v == 'lossless').lower()}",
            "--set",
            f"output_directory={uc_dir / f'results_{v}'}",
        ]
        for v in variants
    }
    seed_pending = None
    if opts.seeded:
        if opts.losses == "both":
            seed_pending = seed_file = uc_dir / SEED_FILE
            info["seed"] = {
                "file": str(seed_file),
                "source": str(uc_dir / "results_lossless"),
                "pending": "built after the lossless run",
            }
        else:
            seed_file, info["seed"] = _lossy_seed(opts, uc_dir, out)
        commands["lossy"] += ["--set", f"{SEED_OPTION}={seed_file}"]
    info.update(
        {
            "case_json": str(case_json),
            "sddp_results": str(sddp_results.resolve()),
            "cut_file": str(cut.resolve()),
            "cut_sha256": sha256_file(cut),
            "boundary_file": str(boundary),
            "param_file": str(param) if param else None,
            "notes": notes,
            "summary": uc_summary(out),
            "options": asdict(opts),
            "gtopt_args": gtopt_args,
            "commands": commands,
        }
    )
    (uc_dir / "gtopt_args.txt").write_text("\n".join(gtopt_args) + "\n", "utf-8")
    _write_info(uc_dir, info)
    return UcWeekRun(case_dir, staged, uc_dir, gtopt_args, commands, info, seed_pending)


def run_uc_week(
    run: UcWeekRun, gtopt: str, extra: list[str] | None = None, threads: int = 0
) -> dict[str, int]:
    """Solve each loss variant (cwd = the case dir); returns the exit codes.

    ``GTOPT_TEST_THREADS`` (gtopt's process core cap) is set to *threads*
    unless already in the environment.  The log of each run goes to
    ``uc_<tag>/log_<variant>.txt``; the first failing run stops the loop.
    With a pending lossless seed the seed CSV is built from
    ``results_lossless`` before the lossy run and recorded in
    ``uc_info.json``.
    """
    env = dict(os.environ)
    if threads > 0:
        env.setdefault("GTOPT_TEST_THREADS", str(threads))
    codes: dict[str, int] = {}
    for variant, argv in run.variants.items():
        if variant == "lossy" and run.seed_pending is not None:
            data = load_json(run.staged_json)
            run.info["seed"] = build_lossless_seed(
                run.uc_dir / "results_lossless", data, run.seed_pending
            )
            _write_info(run.uc_dir, run.info)
            _LOG.info(
                "UC week lossy: seed %s (%d units, %d rows)",
                run.seed_pending,
                run.info["seed"]["units_seeded"],
                run.info["seed"]["rows"],
            )
        log = run.uc_dir / f"log_{variant}.txt"
        cmd = [gtopt, *argv, *(extra or [])]
        _LOG.info("UC week %s: %s (log %s)", variant, " ".join(cmd), log)
        with open(log, "w", encoding="utf-8") as fh:
            proc = subprocess.run(  # noqa: S603 - argument list, no shell
                cmd,
                cwd=run.case_dir,
                env=env,
                stdout=fh,
                stderr=subprocess.STDOUT,
                check=False,
            )
        codes[variant] = proc.returncode
        if proc.returncode != 0:
            break
    return codes
