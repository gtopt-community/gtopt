# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Staged SDDP -> MIP runs (``run_gtopt --stage all|sddp|mip``).

One case, three ways to run it:

``all``
    The case as written: the SDDP / cascade levels and the MIP level in
    one gtopt run (the default; nothing here is involved).

``sddp``
    Only the LP levels.  A cascade keeps its leading levels that relax
    every phase (``model_options.continuous_phases = "all"``); a plain
    SDDP case gets ``continuous_phases = "all"``.  gtopt writes the cut
    files (``cuts/sddp_cuts.csv`` + manifest for the last kept level,
    ``cuts/<level>/sddp_cuts.csv`` for the earlier ones) to
    ``results_sddp/``, and this module adds ``stage_manifest.json`` (the
    case and cut hashes) and ``stage_report.md`` (per-level bounds,
    apertures, reservoir trajectory).

``mip``
    Only the first phase, as a monolithic MIP, with the saved cuts of
    that phase as its future-cost boundary (``future_cost_array``).  The
    SDDP is never rerun, so the stage can be repeated with other solver
    settings.  The cut file's SHA-256 recorded by the ``sddp`` stage is
    checked first; a mismatch or cuts of another case stop the run unless
    ``--force``.  Cuts of a resumed (hot-started) SDDP are accepted when
    gtopt kept the loaded cuts in the saved files
    (``sddp_options.hot_start_cuts_persist``, default true); a resumed
    run with ``hot_start_cuts_persist = false`` saved only its new cuts,
    and the ``mip`` stage refuses them unless ``--allow-resumed-cuts``.

The sub-case of the ``mip`` stage:

* the first phase's stages and blocks (block indices rebased), the
  phase without apertures; scenes and scenarios unchanged;
* ``method = monolithic``, no ``cascade_options``; the model options of
  the case's MIP level (its first level that does not relax every phase)
  without ``continuous_phases``, so phase 0 keeps its integer variables;
* the case's own end-of-horizon FutureCost elements dropped, one
  ``stage_boundary`` element added with the phase-0 cuts
  (``gtopt-cuts transform --role boundary --phase-map <uid>``: phase
  selection only, the sub-case shares the source clock and discounting,
  so no present-value shift);
* ``efin`` / ``efin_cost`` dropped from every element (they target the
  end of the full horizon; the boundary cuts price the phase-end state),
  unless ``--mip-keep-efin``.
"""

from __future__ import annotations

import copy
import csv
import hashlib
import json
import logging
import re
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq

from gtopt_shared.case_files import merge_system_files
from gtopt_shared.future_cost import BOUNDARY_CUT_FILTERS, BOUNDARY_CUTS_MODES
from gtopt_shared.json_input import load_json, logical_json_path
from gtopt_shared.solution_csv import cost_cells, planning_method
from ._paths import options_block

log = logging.getLogger(__name__)

#: ``--stage`` choices.
STAGES = ("all", "sddp", "mip")
#: File each stage writes into its output directory.
STAGE_MANIFEST = "stage_manifest.json"
#: Human-readable stage report.
STAGE_REPORT = "stage_report.md"
#: Manifest format id and version.
STAGE_MANIFEST_FORMAT = "gtopt-stage-manifest"
STAGE_MANIFEST_VERSION = 1
#: Default output directories (relative to the planning JSON).
STAGE_OUTPUT = {"sddp": "results_sddp", "mip": "results_mip"}
#: Text cut file gtopt writes with ``integrity_options.cut_text_output``.
CUT_CSV = "sddp_cuts.csv"
#: Name of the boundary FutureCost element of the ``mip`` stage.
BOUNDARY_NAME = "stage_boundary"
#: Fields dropped from every system element in the ``mip`` stage.
HORIZON_END_FIELDS = ("efin", "efin_cost")
#: ``--mip-solver-options``: ``sddp`` = the solver options of the coupled
#: run's SDDP forward pass (``sddp_options.forward_solver_options`` over
#: ``solver_options``, LP algorithm barrier when unset, as gtopt's SDDP pass
#: default), ``case`` = the case's ``solver_options`` as a monolithic run
#: reads them (the backend's default LP algorithm).
MIP_SOLVER_OPTIONS = ("sddp", "case")
#: gtopt's SDDP pass default LP algorithm (``apply_sddp_pass_defaults``).
SDDP_DEFAULT_ALGORITHM = "barrier"
#: Boundary-cut sharing modes accepted by ``--mip-cut-sharing``.
CUT_SHARING = ("per_scene", "shared", "multicut")
#: ``--mip-boundary-mode`` / ``--mip-cut-filter`` value that copies the
#: setting from the case's own FutureCost element (the end-of-horizon
#: boundary, e.g. the plp2gtopt PLP planes), so one choice serves both
#: boundary files.
FROM_CASE = "case"
#: ``--mip-boundary-mode`` values: ``case`` or a ``FutureCost.mode``.
MIP_BOUNDARY_MODES = (FROM_CASE, *BOUNDARY_CUTS_MODES)
#: ``--mip-cut-filter`` values: ``case`` or a ``FutureCost.cut_filter``.
MIP_CUT_FILTERS = (FROM_CASE, *BOUNDARY_CUT_FILTERS)
#: Modes whose terminal layout is not the per-scene multicut one.
_NO_MULTICUT_MODES = ("phi_expectation", "average")
#: CPLEX directives of an iterative-LP prm that are wrong for a MIP root.
_LP_ONLY_PRM = (
    "CPXPARAM_LPMethod",
    "CPXPARAM_Advance",
    "CPXPARAM_SolutionType",
    "CPXPARAM_Preprocessing_Presolve",
)


class StageError(RuntimeError):
    """A stage cannot be prepared (bad case, missing or foreign cuts)."""


@dataclass
class StageRun:  # pylint: disable=too-many-instance-attributes
    """A prepared stage: the staged planning JSON and its bookkeeping."""

    stage: str
    case_json: Path
    staged_json: Path
    output_directory: str
    info: dict[str, Any] = field(default_factory=dict)
    notes: list[str] = field(default_factory=list)
    #: ``--set`` arguments for gtopt, ahead of the user's own (which win).
    gtopt_args: list[str] = field(default_factory=list)


# ---------------------------------------------------------------------------
# small helpers
# ---------------------------------------------------------------------------


def sha256_file(path: Path) -> str:
    """Hex SHA-256 of *path*'s bytes."""
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _load(path: Path) -> dict[str, Any]:
    """The planning JSON at *path* (plain, ``.json.gz`` or ``.json.zst``)."""
    try:
        data = load_json(path)
    except (OSError, ValueError) as exc:
        raise StageError(f"cannot read {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise StageError(f"{path}: not a planning JSON object")
    return data


def _dump(data: dict[str, Any], path: Path) -> None:
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(data, fh, indent=2)
        fh.write("\n")


def phase_is_continuous(spec: Any, index: int) -> bool:
    """Whether ``continuous_phases = spec`` relaxes phase *index* (0-based).

    Accepts ``"all"`` / ``"none"``, ``"a:b"`` / ``"a:"`` / ``":b"``
    (half-open), a single index, comma lists of those, and int lists.
    """
    if spec is None:
        return False
    if isinstance(spec, bool):
        return spec
    if isinstance(spec, int):
        return spec == index
    if isinstance(spec, (list, tuple)):
        return any(phase_is_continuous(s, index) for s in spec)
    text = str(spec).strip().lower()
    if text in ("all", "*"):
        return True
    if text in ("", "none"):
        return False
    for part in text.split(","):
        part = part.strip()
        if ":" in part:
            lo_s, hi_s = part.split(":", 1)
            lo = int(lo_s) if lo_s.strip() else 0
            hi = int(hi_s) if hi_s.strip() else None
            if index >= lo and (hi is None or index < hi):
                return True
        elif part and int(part) == index:
            return True
    return False


def _relaxes_all(level: dict[str, Any]) -> bool:
    spec = (level.get("model_options") or {}).get("continuous_phases")
    return isinstance(spec, str) and spec.strip().lower() == "all"


def _level_name(level: dict[str, Any], index: int) -> str:
    return str(level.get("name") or f"level_{index}")


def _method(opts: dict[str, Any]) -> str:
    return str(opts.get("method", "monolithic")).lower()


def _common_options(
    opts: dict[str, Any], output_directory: str, deterministic: bool
) -> None:
    opts["output_directory"] = output_directory
    if deterministic:
        opts.setdefault("solver_options", {})["deterministic_parallel"] = True


def _set_values(gtopt_extra: list[str]) -> list[str]:
    """The ``key=value`` arguments of every ``--set`` in *gtopt_extra*."""
    out: list[str] = []
    for i, arg in enumerate(gtopt_extra):
        if arg == "--set" and i + 1 < len(gtopt_extra):
            out.append(gtopt_extra[i + 1])
        elif arg.startswith("--set="):
            out.append(arg[len("--set=") :])
    return out


def resumed_sddp(opts: dict[str, Any], gtopt_extra: list[str]) -> list[str]:
    """Reasons the SDDP run starts from earlier cuts."""
    reasons: list[str] = []
    sddp = opts.get("sddp_options") or {}
    mode = str(sddp.get("cut_recovery_mode") or "none").lower()
    if mode != "none":
        reasons.append(f"sddp_options.cut_recovery_mode = {mode}")
    for arg in gtopt_extra:
        if arg in ("--hot-start", "--recover") or arg.startswith(
            ("--hot-start=", "--recover=")
        ):
            if arg not in ("--recover=false", "--hot-start=false"):
                reasons.append(f"gtopt {arg}")
    for kv in _set_values(gtopt_extra):
        if kv.startswith("sddp_options.cut_recovery_mode=") and not kv.endswith(
            "=none"
        ):
            reasons.append(f"--set {kv}")
    return reasons


def _is_false(value: Any) -> bool:
    return value is False or str(value).strip().lower() in ("false", "0", "off")


def hot_start_cuts_persist(opts: dict[str, Any], gtopt_extra: list[str]) -> bool:
    """Whether a resumed SDDP keeps the loaded cuts in its saved cut files.

    gtopt's ``sddp_options.hot_start_cuts_persist`` (default true) puts the
    cuts a hot start loads into the cut store, so the files the run saves
    hold them.  False when the case (top level or any cascade level) or a
    ``--set`` turns it off: the files then hold only the new cuts.
    """
    persist = True
    sources = [opts.get("sddp_options") or {}]
    levels = (opts.get("cascade_options") or {}).get("level_array") or []
    sources += [(lv.get("sddp_options") or {}) for lv in levels]
    if any(_is_false(src.get("hot_start_cuts_persist", True)) for src in sources):
        persist = False
    for kv in _set_values(gtopt_extra):
        key, _, value = kv.partition("=")
        if key.endswith("sddp_options.hot_start_cuts_persist"):
            persist = not _is_false(value)
    return persist


# ---------------------------------------------------------------------------
# --stage sddp
# ---------------------------------------------------------------------------


def make_sddp_case(
    data: dict[str, Any], *, deterministic: bool = False
) -> tuple[dict[str, Any], dict[str, Any]]:
    """The ``sddp`` stage case: LP levels only, cut text output on."""
    out = copy.deepcopy(data)
    opts = out.setdefault("options", {})
    method = _method(opts)
    info: dict[str, Any] = {"method": method}
    if method == "cascade":
        levels = (opts.get("cascade_options") or {}).get("level_array") or []
        if not levels:
            raise StageError("cascade case without cascade_options.level_array")
        kept: list[dict[str, Any]] = []
        for lvl in levels:
            if not _relaxes_all(lvl):
                break
            kept.append(lvl)
        if not kept:
            raise StageError(
                "the first cascade level does not relax every phase "
                '(model_options.continuous_phases = "all"): no SDDP stage '
                "to split off"
            )
        dropped = levels[len(kept) :]
        opts["cascade_options"]["level_array"] = kept
        info["levels"] = [_level_name(lv, i) for i, lv in enumerate(kept)]
        info["levels_dropped"] = [
            _level_name(lv, len(kept) + i) for i, lv in enumerate(dropped)
        ]
    elif method == "sddp":
        mo = opts.setdefault("model_options", {})
        info["continuous_phases_was"] = mo.get("continuous_phases")
        mo["continuous_phases"] = "all"
        info["levels"] = ["sddp"]
        info["levels_dropped"] = []
    else:
        raise StageError(
            f"--stage sddp needs a sddp or cascade case (method is '{method}')"
        )
    opts.setdefault("integrity_options", {})["cut_text_output"] = True
    _common_options(opts, STAGE_OUTPUT["sddp"], deterministic)
    return out, info


# ---------------------------------------------------------------------------
# --stage mip
# ---------------------------------------------------------------------------


def _mip_model_options(opts: dict[str, Any]) -> dict[str, Any]:
    """Top-level model options overlaid with the case's MIP level ones."""
    mo = copy.deepcopy(opts.get("model_options") or {})
    if _method(opts) == "cascade":
        levels = (opts.get("cascade_options") or {}).get("level_array") or []
        mip = next((lv for lv in levels if not _relaxes_all(lv)), None)
        if mip is None and levels:
            mip = levels[-1]
        if mip is not None:
            mo.update(copy.deepcopy(mip.get("model_options") or {}))
    return mo


def first_phase_simulation(sim: dict[str, Any]) -> tuple[dict[str, Any], int]:
    """The simulation restricted to its first phase; returns (sim, uid)."""
    phases = sim.get("phase_array") or []
    stages = sim.get("stage_array") or []
    blocks = sim.get("block_array") or []
    if not phases:
        raise StageError("--stage mip needs simulation.phase_array")
    ph0 = phases[0]
    fs = int(ph0.get("first_stage", 0))
    cs = int(ph0.get("count_stage", len(stages) - fs))
    sub_stages = copy.deepcopy(stages[fs : fs + cs])
    if not sub_stages:
        raise StageError("the first phase has no stages")
    firsts = [int(s.get("first_block", 0)) for s in sub_stages]
    ends = [
        int(s.get("first_block", 0)) + int(s.get("count_block", 0)) for s in sub_stages
    ]
    lo, hi = min(firsts), max(ends)
    for st in sub_stages:
        st["first_block"] = int(st.get("first_block", 0)) - lo
    out = copy.deepcopy(sim)
    out["block_array"] = copy.deepcopy(blocks[lo:hi])
    out["stage_array"] = sub_stages
    phase = copy.deepcopy(ph0)
    phase["first_stage"] = 0
    phase["count_stage"] = len(sub_stages)
    phase.pop("apertures", None)
    phase.pop("aperture_system_file", None)
    out["phase_array"] = [phase]
    out.pop("aperture_array", None)
    uid = int(ph0.get("uid", 1))
    return out, uid


def _drop_horizon_end(system: dict[str, Any]) -> list[str]:
    dropped: list[str] = []
    for key, arr in system.items():
        if not key.endswith("_array") or not isinstance(arr, list):
            continue
        for el in arr:
            if not isinstance(el, dict):
                continue
            for f in HORIZON_END_FIELDS:
                if f in el:
                    el.pop(f)
                    dropped.append(f"{key[: -len('_array')]}:{el.get('name')}.{f}")
    return dropped


def _case_boundary_setting(
    value: str | None, elements: list[dict[str, Any]], key: str
) -> str | None:
    """*value*, or the case element's *key* when *value* is ``case``."""
    if value != FROM_CASE:
        return value
    for fc in elements:
        if fc.get(key) is not None:
            return str(fc[key])
    return None


def contingency_off_notes(case: dict[str, Any]) -> list[str]:
    """A warning when *case* has contingencies but no N-1 rows (mode off).

    A SDDP / cascade case carries ``contingency_mode`` off (gtopt builds the
    N-1 rows on ``method = monolithic`` only), and the MIP stage inherits it.
    """
    outages = (case.get("system") or {}).get("contingency_array") or []
    mo = (case.get("options") or {}).get("model_options") or {}
    if not outages or str(mo.get("contingency_mode", "off")) != "off":
        return []
    return [
        f"WARNING: N-1 security is off: the case has {len(outages)} contingencies "
        "and model_options.contingency_mode is off, so this MIP builds no N-1 "
        "rows; pass --set model_options.contingency_mode=<mode> to gtopt to "
        "build them"
    ]


def make_mip_case(  # pylint: disable=too-many-arguments,too-many-locals
    data: dict[str, Any],
    boundary_cuts: Path,
    *,
    deterministic: bool = False,
    keep_efin: bool = False,
    cut_sharing: str = "per_scene",
    param_file: Path | None = None,
    solver_options: str = "sddp",
    boundary_mode: str | None = None,
    cut_filter: str | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """The ``mip`` stage sub-case (see the module docstring).

    *boundary_mode* / *cut_filter* set ``FutureCost.mode`` /
    ``FutureCost.cut_filter`` of the imported boundary; ``case`` copies the
    case's own FutureCost value (the end-of-horizon boundary), None leaves
    the field unset (gtopt's default: ``separated``, ``none``).
    """
    if cut_sharing not in CUT_SHARING:
        raise StageError(f"cut sharing '{cut_sharing}' not in {CUT_SHARING}")
    if boundary_mode is not None and boundary_mode not in MIP_BOUNDARY_MODES:
        raise StageError(f"boundary mode '{boundary_mode}' not in {MIP_BOUNDARY_MODES}")
    if cut_filter is not None and cut_filter not in MIP_CUT_FILTERS:
        raise StageError(f"cut filter '{cut_filter}' not in {MIP_CUT_FILTERS}")
    if solver_options not in MIP_SOLVER_OPTIONS:
        raise StageError(
            f"solver options '{solver_options}' not in {MIP_SOLVER_OPTIONS}"
        )
    out = copy.deepcopy(data)
    opts = out.setdefault("options", {})
    method = _method(opts)
    if method not in ("sddp", "cascade"):
        raise StageError(
            f"--stage mip needs a sddp or cascade case (method is '{method}')"
        )
    mo = _mip_model_options(opts)
    relaxed = phase_is_continuous(mo.pop("continuous_phases", None), 0)
    if relaxed:
        mo["continuous_phases"] = "all"
    opts["model_options"] = mo
    opts["method"] = "monolithic"
    opts.pop("cascade_options", None)
    sim, phase_uid = first_phase_simulation(out.get("simulation") or {})
    out["simulation"] = sim
    system = out.setdefault("system", {})
    case_fcs = [
        fc for fc in system.get("future_cost_array") or [] if isinstance(fc, dict)
    ]
    replaced = [str(fc.get("name")) for fc in case_fcs]
    mode = _case_boundary_setting(boundary_mode, case_fcs, "mode")
    filt = _case_boundary_setting(cut_filter, case_fcs, "cut_filter")
    if mode in _NO_MULTICUT_MODES and cut_sharing == "multicut":
        raise StageError(
            f"boundary mode '{mode}' cannot use cut sharing 'multicut' "
            "(its terminal layout is not one varphi per scene)"
        )
    element: dict[str, Any] = {
        "uid": 1,
        "name": BOUNDARY_NAME,
        "description": "phase-0 boundary cuts of the sddp stage",
        "cuts_file": str(boundary_cuts),
        "sharing": cut_sharing,
        "cut_splice": "off",
    }
    if mode is not None:
        element["mode"] = mode
    if filt is not None:
        element["cut_filter"] = filt
    system["future_cost_array"] = [element]
    dropped = [] if keep_efin else _drop_horizon_end(system)
    algo_from = "case"
    if solver_options == "sddp":
        algo_from = _sddp_solver_options(opts)
    if param_file is not None:
        opts.setdefault("solver_options", {})["param_file"] = str(param_file)
    _common_options(opts, STAGE_OUTPUT["mip"], deterministic)
    info = {
        "phase_uid": phase_uid,
        "num_stages": len(sim["stage_array"]),
        "num_blocks": len(sim["block_array"]),
        "phase0_integer": not relaxed,
        "future_cost_replaced": replaced,
        "horizon_end_fields_dropped": dropped,
        "cut_sharing": cut_sharing,
        "boundary_mode": mode,
        "cut_filter": filt,
        "solver_options_from": algo_from,
    }
    return out, info


def _sddp_solver_options(opts: dict[str, Any]) -> str:
    """Give the sub-case the coupled SDDP forward pass's solver options.

    A degenerate fixed-integer pricing LP has several optimal duals; the
    vertex the solver lands on depends on the LP algorithm.  The coupled
    run prices phase 0 in its SDDP forward pass, which uses
    ``sddp_options.forward_solver_options`` (else ``solver_options``)
    with barrier as the default algorithm; a monolithic run would use the
    backend's default instead.  Returns where the options came from.
    """
    so = dict(opts.get("solver_options") or {})
    fwd = (opts.get("sddp_options") or {}).get("forward_solver_options")
    origin = "solver_options"
    if isinstance(fwd, dict) and fwd:
        so.update(copy.deepcopy(fwd))
        origin = "sddp_options.forward_solver_options"
    algo = str(so.get("algorithm", "default")).lower()
    if algo in ("default", "default_algo", "0"):
        so["algorithm"] = SDDP_DEFAULT_ALGORITHM
        origin += f" + SDDP pass default algorithm {SDDP_DEFAULT_ALGORITHM}"
    opts["solver_options"] = so
    return origin


#: Non-optional solver fields passed to gtopt as ``--set`` as well: before
#: the planning-file merge layered them (``PlanningOptions::merge`` with
#: ``merge_pass``), gtopt dropped every one of them from a planning JSON,
#: so the forward-pass values reach the MIP whichever gtopt runs it.
SET_ONLY_SOLVER_FIELDS = (
    "algorithm",
    "threads",
    "presolve",
    "log_level",
    "crossover",
    "max_fallbacks",
    "advanced_basis",
)


def solver_set_args(opts: dict[str, Any]) -> list[str]:
    """``--set solver_options.<f>=<v>`` for :data:`SET_ONLY_SOLVER_FIELDS`."""
    so = opts.get("solver_options") or {}
    args: list[str] = []
    for key in SET_ONLY_SOLVER_FIELDS:
        if key in so:
            val = so[key]
            text = str(val).lower() if isinstance(val, bool) else str(val)
            args += ["--set", f"solver_options.{key}={text}"]
    return args


def mip_param_file(case_dir: Path, input_directory: str, out_path: Path) -> Path | None:
    """A MIP copy of the case's ``solvers/cplex.prm`` without its LP pins.

    plp2gtopt retunes the bundled prm for iterative LP solves (dual
    simplex, advanced basis, presolve off): wrong for a MIP root.  Returns
    the written path, or None when the case has no ``cplex.prm`` or it
    pins none of those directives.
    """
    src = (case_dir / input_directory / "solvers" / "cplex.prm").resolve()
    if not src.is_file():
        return None
    lines = src.read_text(encoding="utf-8").splitlines()
    kept = [ln for ln in lines if not ln.strip().startswith(_LP_ONLY_PRM)]
    if len(kept) == len(lines):
        return None
    kept = [ln for ln in kept if "plp2gtopt iterative" not in ln]
    kept.append("# --- run_gtopt --stage mip: LP-only pins of the case prm dropped ---")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(kept) + "\n", encoding="utf-8")
    return out_path


# ---------------------------------------------------------------------------
# cut files and stage manifests
# ---------------------------------------------------------------------------


def find_cut_file(results: Path, level: str | None = None) -> Path:
    """The text cut file of *level* (default: the last level) in *results*."""
    cuts = results / "cuts"
    if level:
        cand = cuts / level / CUT_CSV
        if cand.is_file():
            return cand
        man = read_stage_manifest(results)
        if man and (man.get("sddp") or {}).get("levels", [None])[-1] == level:
            cand = cuts / CUT_CSV
            if cand.is_file():
                return cand
        raise StageError(f"no cut file for level '{level}' under {cuts}")
    cand = cuts / CUT_CSV
    if not cand.is_file():
        raise StageError(
            f"{cand} not found (the sddp stage writes it with "
            "integrity_options.cut_text_output)"
        )
    return cand


def read_stage_manifest(results: Path) -> dict[str, Any] | None:
    """The stage manifest of *results*, or None."""
    path = results / STAGE_MANIFEST
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    return data if isinstance(data, dict) else None


def write_stage_manifest(results: Path, payload: dict[str, Any]) -> Path:
    """Write ``stage_manifest.json`` into *results*."""
    results.mkdir(parents=True, exist_ok=True)
    doc = {
        "format": STAGE_MANIFEST_FORMAT,
        "format_version": STAGE_MANIFEST_VERSION,
        "created_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        **payload,
    }
    path = results / STAGE_MANIFEST
    _dump(doc, path)
    return path


def check_cuts_from(  # pylint: disable=too-many-arguments
    cuts_from: Path,
    case_sha: str,
    level: str | None,
    *,
    force: bool = False,
    allow_resumed: bool = False,
) -> tuple[Path, dict[str, Any] | None, list[str]]:
    """Locate and guard the cuts of an ``sddp`` stage.

    Returns ``(cut_csv, sddp_manifest, warnings)``; raises StageError on a
    guard failure unless *force* (or *allow_resumed* for the resume guard).
    """
    warnings: list[str] = []
    man = read_stage_manifest(cuts_from)
    problems: list[str] = []
    if man is None:
        problems.append(f"{cuts_from / STAGE_MANIFEST} not found (not an sddp stage)")
    elif man.get("stage") != "sddp":
        problems.append(f"{cuts_from} holds a '{man.get('stage')}' stage, not sddp")
    cut = find_cut_file(cuts_from, level)
    if man is not None:
        if man.get("case_sha256") != case_sha:
            problems.append(
                "the cuts come from another case (planning JSON sha256 "
                f"{str(man.get('case_sha256'))[:12]} != {case_sha[:12]})"
            )
        rec = {c.get("path"): c for c in man.get("cuts", [])}
        rel = str(cut.relative_to(cuts_from))
        entry = rec.get(rel)
        if entry is None:
            problems.append(f"{rel} is not recorded in the stage manifest")
        elif entry.get("sha256") != sha256_file(cut):
            problems.append(f"{rel} changed since the sddp stage (sha256 mismatch)")
        if man.get("gtopt_rc", 0) != 0:
            problems.append(f"the sddp stage ended with gtopt rc {man.get('gtopt_rc')}")
        resumed = man.get("resumed") or []
        if resumed and not man.get("resumed_cuts_persist", False):
            msg = (
                "the sddp stage resumed from earlier cuts ("
                + "; ".join(resumed)
                + ") with sddp_options.hot_start_cuts_persist = false: its "
                "cut file misses the loaded cuts"
            )
            if allow_resumed:
                warnings.append(msg)
            else:
                problems.append(msg + "; pass --allow-resumed-cuts to use it")
        conv = (man.get("sddp") or {}).get("converged")
        if conv is False:
            warnings.append("the sddp stage did not report convergence")
    if problems:
        if not force:
            raise StageError("; ".join(problems))
        warnings.extend(f"--force: {p}" for p in problems)
    return cut, man, warnings


def transform_boundary(
    cut_csv: Path, target_json: Path, phase_uid: int, out: Path
) -> int:
    """``gtopt-cuts transform --role boundary --phase-map <uid>`` in-process."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts._cli import build_parser, cmd_transform
    from gtopt_cuts.splice import SpliceError

    args = build_parser().parse_args(
        [
            "transform",
            str(cut_csv),
            "-o",
            str(out),
            "--role",
            "boundary",
            "--phase-map",
            f"{phase_uid}:{phase_uid}",
            "--target",
            str(target_json),
            "--missing-state",
            "fail",
        ]
    )
    try:
        return int(cmd_transform(args))
    except (SpliceError, OSError, ValueError) as exc:
        raise StageError(f"gtopt-cuts transform of {cut_csv}: {exc}") from exc


# ---------------------------------------------------------------------------
# preparation (called by main before the gtopt run)
# ---------------------------------------------------------------------------


@dataclass
class StageOptions:  # pylint: disable=too-many-instance-attributes
    """The ``--stage`` flags of run_gtopt."""

    stage: str = "all"
    cuts_from: Path | None = None
    level: str | None = None
    force: bool = False
    allow_resumed_cuts: bool = False
    deterministic: bool = False
    mip_keep_efin: bool = False
    mip_cut_sharing: str = "per_scene"
    mip_boundary_mode: str | None = None
    mip_cut_filter: str | None = None
    mip_solver_options: str = "sddp"
    solver: str | None = None


def _case_stem(case_json: Path) -> str:
    """``x`` for ``x.json`` / ``x.json.gz`` / ``x.json.zst``."""
    return logical_json_path(case_json).stem


def staged_path(case_json: Path, stage: str) -> Path:
    """Sibling planning JSON of *stage* (``<stem>.stage_<stage>.json``)."""
    return case_json.with_name(f"{_case_stem(case_json)}.stage_{stage}.json")


def prepare_stage(
    case_json: Path, so: StageOptions, gtopt_extra: list[str]
) -> StageRun:
    """Write the staged planning JSON of ``so.stage`` next to *case_json*."""
    if so.stage not in STAGE_OUTPUT:
        raise StageError(f"unknown stage '{so.stage}' (sddp or mip)")
    data = _load(case_json)
    case_sha = sha256_file(case_json)
    opts = options_block(data)
    staged = staged_path(case_json, so.stage)
    run = StageRun(
        stage=so.stage,
        case_json=case_json,
        staged_json=staged,
        output_directory=STAGE_OUTPUT[so.stage],
    )
    run.info["case_sha256"] = case_sha
    if so.stage == "sddp":
        out, info = make_sddp_case(data, deterministic=so.deterministic)
        run.info["sddp"] = info
        staged_opts = options_block(out)
        run.info["resumed"] = resumed_sddp(staged_opts, gtopt_extra)
        persist = hot_start_cuts_persist(staged_opts, gtopt_extra)
        run.info["resumed_cuts_persist"] = persist
        for r in run.info["resumed"]:
            if persist:
                run.notes.append(f"resumed SDDP ({r}): the loaded cuts are kept")
            else:
                run.notes.append(
                    f"resumed SDDP ({r}) with hot_start_cuts_persist = false: "
                    "the mip stage will refuse these cuts unless "
                    "--allow-resumed-cuts"
                )
        _dump(out, staged)
        return run
    cuts_from = so.cuts_from or case_json.parent / STAGE_OUTPUT["sddp"]
    cut, man, warnings = check_cuts_from(
        cuts_from,
        case_sha,
        so.level,
        force=so.force,
        allow_resumed=so.allow_resumed_cuts,
    )
    run.notes.extend(warnings)
    mip_dir = case_json.parent / f"{_case_stem(case_json)}.stage_mip"
    mip_dir.mkdir(parents=True, exist_ok=True)
    param = None
    if (so.solver or "").lower() == "cplex":
        param = mip_param_file(
            case_json.parent,
            str(opts.get("input_directory", ".")),
            mip_dir / "cplex.prm",
        )
        if param is not None:
            run.notes.append(f"MIP cplex prm (LP-only pins dropped): {param}")
    boundary = (mip_dir / "boundary_cuts.csv").resolve()
    # Merged: make_mip_case also edits the elements of the fragments.
    out, info = make_mip_case(
        merge_system_files(data, case_json),
        boundary,
        deterministic=so.deterministic,
        keep_efin=so.mip_keep_efin,
        cut_sharing=so.mip_cut_sharing,
        param_file=param,
        solver_options=so.mip_solver_options,
        boundary_mode=so.mip_boundary_mode,
        cut_filter=so.mip_cut_filter,
    )
    if so.mip_solver_options == "sddp":
        run.gtopt_args = solver_set_args(out["options"])
    _dump(out, staged)
    rc = transform_boundary(cut, staged, int(info["phase_uid"]), boundary)
    if rc != 0 or not boundary.is_file():
        raise StageError(f"gtopt-cuts transform failed (rc {rc}) on {cut}")
    run.info["mip"] = info
    if not any("contingency_mode" in arg for arg in gtopt_extra):
        run.notes.extend(contingency_off_notes(out))
    run.info["cuts_from"] = str(cuts_from.resolve())
    run.info["cut_file"] = str(cut.resolve())
    run.info["cut_sha256"] = sha256_file(cut)
    run.info["boundary_file"] = str(boundary)
    run.info["boundary_sha256"] = sha256_file(boundary)
    run.info["sddp_manifest_sha256"] = (
        sha256_file(cuts_from / STAGE_MANIFEST) if man is not None else None
    )
    run.info["guard_warnings"] = warnings
    run.info["gtopt_args"] = run.gtopt_args
    return run


# ---------------------------------------------------------------------------
# after the gtopt run: manifest + report
# ---------------------------------------------------------------------------


def _read_json(path: Path) -> dict[str, Any]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {}
    return data if isinstance(data, dict) else {}


def _cut_entries(results: Path) -> list[dict[str, Any]]:
    entries: list[dict[str, Any]] = []
    for cut in sorted((results / "cuts").glob(f"**/{CUT_CSV}")):
        rel = str(cut.relative_to(results))
        level = cut.parent.name if cut.parent != results / "cuts" else None
        with open(cut, encoding="utf-8") as fh:
            n = max(sum(1 for _ in fh) - 1, 0)
        entries.append(
            {
                "path": rel,
                "level": level,
                "sha256": sha256_file(cut),
                "num_cuts": n,
            }
        )
    return entries


def _status_summary(results: Path) -> dict[str, Any]:
    st = _read_json(results / "solver_status.json")
    keys = (
        "status",
        "converged",
        "iteration",
        "lower_bound",
        "upper_bound",
        "gap",
        "solver",
        "elapsed_s",
        "aperture_summary",
    )
    return {k: st[k] for k in keys if k in st}


def _levels_summary(results: Path) -> list[dict[str, Any]]:
    prog = _read_json(results / "cuts" / "cascade_progress.json")
    return [
        {k: lv.get(k) for k in ("name", "status", "converged", "iters")}
        for lv in prog.get("levels", [])
    ]


_DROP_RE = re.compile(
    r"Aperture \[(?P<where>[^\]]+)\]: (?P<dropped>\d+) of (?P<total>\d+) "
    r"apertures dropped \((?P<timeout>\d+) timed out"
)


def aperture_drops(results: Path) -> dict[str, Any]:
    """Aperture drops in the run logs, split timeout vs genuine.

    gtopt logs one warning per (iteration, scene, phase) backward pass
    that dropped apertures: ``N of M apertures dropped (K timed out ...)``.
    ``genuine`` = N - K (infeasible / numerical / non-optimal).
    """
    out: dict[str, Any] = {"events": 0, "dropped": 0, "timeout": 0, "genuine": 0}
    worst: list[tuple[int, str]] = []
    for logf in sorted((results / "logs").glob("gtopt*.log")):
        text = logf.read_text(encoding="utf-8", errors="replace")
        for m in _DROP_RE.finditer(text):
            dropped, timeout = int(m["dropped"]), int(m["timeout"])
            out["events"] += 1
            out["dropped"] += dropped
            out["timeout"] += timeout
            out["genuine"] += dropped - timeout
            if dropped > timeout:
                worst.append(
                    (dropped - timeout, f"{m['where']} {dropped}/{m['total']}")
                )
    out["worst_genuine"] = [w for _, w in sorted(worst, reverse=True)[:5]]
    return out


def _read_long(path: Path) -> Any:
    """A gtopt long-format output table (scene/phase/stage/block/uid/value)."""
    if not path.exists():
        return None
    try:
        df = pq.read_table(path).to_pandas()
    except (OSError, ValueError):
        return None
    if "value" not in df.columns or "uid" not in df.columns:
        return None
    return df


def reservoir_trajectory(results: Path) -> list[dict[str, Any]]:
    """Per-reservoir end-of-stage volume, min / mean / max over the scenes."""
    df = _read_long(results / "Reservoir" / "efin_sol.parquet")
    if df is None or "stage" not in df.columns:
        return []
    df = df.astype({"uid": int, "stage": int})
    g = df.groupby(["uid", "stage"])["value"].agg(["min", "mean", "max"])
    return [
        {
            "reservoir": int(uid),
            "stage": int(stage),
            "min": float(row["min"]),
            "mean": float(row["mean"]),
            "max": float(row["max"]),
        }
        for (uid, stage), row in g.iterrows()
    ]


def negative_lmps(results: Path, tol: float = 1e-6) -> dict[str, Any]:
    """Negative bus balance duals (the A/B attribution stays manual)."""
    df = _read_long(results / "Bus" / "balance_dual.parquet")
    if df is None or df.empty:
        return {}
    neg = df[df["value"] < -tol]
    return {
        "values": int(len(df)),
        "negative": int(len(neg)),
        "buses_with_negative": sorted({int(u) for u in neg["uid"]}),
        "min": float(df["value"].min()),
    }


def scene_objectives(results: Path) -> dict[str, float]:
    """Cost per scene of ``solution.csv`` (:func:`cost_cells`)."""
    path = results / "solution.csv"
    out: dict[str, float] = {}
    if not path.is_file():
        return out
    with open(path, encoding="utf-8", newline="") as fh:
        cells = list(csv.DictReader(fh))
    for row in cost_cells(cells, planning_method(results)):
        try:
            val = float(row.get("obj_value") or "nan")
        except ValueError:
            continue
        scene = str(row.get("scene", ""))
        out[scene] = out.get(scene, 0.0) + val
    return out


def _report_md(stage: str, doc: dict[str, Any]) -> str:
    out = [f"# run_gtopt --stage {stage}", ""]
    out.append(f"- case: `{doc.get('case_json')}` (sha256 {doc.get('case_sha256')})")
    out.append(f"- staged JSON: `{doc.get('staged_json')}`")
    out.append(f"- gtopt rc: {doc.get('gtopt_rc')}")
    st = doc.get("status") or {}
    if st:
        out.append(
            f"- status: {st.get('status')}, converged {st.get('converged')}, "
            f"iteration {st.get('iteration')}, LB {st.get('lower_bound')}, "
            f"UB {st.get('upper_bound')}, gap {st.get('gap')}"
        )
    if doc.get("cut_file"):
        out.append(
            f"- cuts: `{doc['cut_file']}` (sha256 {doc.get('cut_sha256')}), "
            f"boundary `{doc.get('boundary_file')}` "
            f"(sha256 {doc.get('boundary_sha256')})"
        )
    for scene, obj in (doc.get("objective") or {}).items():
        out.append(f"- objective scene {scene}: {obj:.10g}")
    for note in doc.get("notes") or []:
        out.append(f"- note: {note}")
    levels = doc.get("levels") or []
    if levels:
        out += ["", "## Levels", "", "| level | status | converged | iterations |"]
        out.append("|---|---|---|---|")
        for lv in levels:
            out.append(
                f"| {lv.get('name')} | {lv.get('status')} | {lv.get('converged')} "
                f"| {lv.get('iters')} |"
            )
    cuts = doc.get("cuts") or []
    if cuts:
        out += ["", "## Cut files", "", "| file | level | cuts | sha256 |"]
        out.append("|---|---|---|---|")
        for c in cuts:
            out.append(
                f"| {c['path']} | {c.get('level') or '(last)'} | {c['num_cuts']} "
                f"| {c['sha256'][:16]} |"
            )
    ap = st.get("aperture_summary")
    drops = doc.get("aperture_drops")
    if ap or (drops and drops.get("events")):
        out += ["", "## Apertures", ""]
        if ap:
            out.append(f"- summary: {json.dumps(ap)}")
        if drops and drops.get("events"):
            out.append(
                f"- dropped: {drops['dropped']} in {drops['events']} backward "
                f"solves; {drops['timeout']} timed out, {drops['genuine']} "
                "genuine (infeasible / numerical / non-optimal)"
            )
            for w in drops.get("worst_genuine") or []:
                out.append(f"  - genuine drops at {w}")
    traj = doc.get("reservoir_trajectory") or []
    if traj:
        out += ["", "## Reservoir end-of-stage volume", ""]
        out.append("| reservoir | stage | min | mean | max |")
        out.append("|---|---|---|---|---|")
        for r in traj:
            out.append(
                f"| {r['reservoir']} | {r['stage']} | {r['min']:.4g} "
                f"| {r['mean']:.4g} | {r['max']:.4g} |"
            )
    neg = doc.get("negative_lmps") or {}
    if neg:
        out += ["", "## Negative LMPs", ""]
        out.append(
            f"- {neg['negative']} of {neg['values']} bus balance duals < 0 "
            f"(min {neg['min']:.4g}); buses: "
            f"{', '.join(str(b) for b in neg['buses_with_negative']) or '-'}"
        )
        out.append(
            "- attribution (KVL angular coupling vs other) is not automatic: "
            "compare against a run without Kirchhoff / losses"
        )
    out.append("")
    return "\n".join(out)


def finish_stage(run: StageRun, results: Path, rc: int) -> dict[str, Any]:
    """Write the stage manifest and report into *results* after the run."""
    doc: dict[str, Any] = {
        "stage": run.stage,
        "case_json": str(run.case_json.resolve()),
        "staged_json": str(run.staged_json.resolve()),
        "staged_json_sha256": (
            sha256_file(run.staged_json) if run.staged_json.is_file() else None
        ),
        "gtopt_rc": rc,
        "notes": run.notes,
        **run.info,
    }
    doc["status"] = _status_summary(results)
    if run.stage == "sddp":
        doc["cuts"] = _cut_entries(results)
        doc["levels"] = _levels_summary(results)
        doc["sddp"] = {
            **run.info.get("sddp", {}),
            "converged": doc["status"].get("converged"),
        }
        doc["aperture_drops"] = aperture_drops(results)
        doc["reservoir_trajectory"] = reservoir_trajectory(results)
    else:
        doc["objective"] = scene_objectives(results)
        doc["negative_lmps"] = negative_lmps(results)
    write_stage_manifest(results, doc)
    (results / STAGE_REPORT).write_text(_report_md(run.stage, doc), encoding="utf-8")
    return doc
