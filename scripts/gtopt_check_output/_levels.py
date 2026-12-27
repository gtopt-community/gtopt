# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Output checks of every cascade level (and of the final output).

A cascade run with ``cascade_options.write_level_outputs`` writes every
intermediate level into ``<out>/<level name>/`` (solution, duals,
``level_summary.json`` with the level's bounds), and the last active level
into ``<out>`` itself; ``<out>/cascade_levels.csv`` holds one row per
finished level.  A monolithic or SDDP run has only ``<out>``.

:func:`discover_levels` lists them in level order, :func:`level_planning`
gives each level the model options it was solved with (the cascade
merges ``level_array[i].model_options`` into the base options, level
after level), :func:`check_level_bounds` reports LB / UB / gap /
convergence, and :func:`run_level_checks` runs the whole output check set
on one level and writes ``<out>/checks/<level>.json``;
:func:`write_levels_summary` writes ``<out>/checks/summary.json`` with one
compact entry per level.
"""

from __future__ import annotations

import copy
import csv
import json
import logging
import math
from collections.abc import Iterable
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.json_input import resolve_json_path

from ._checks import Finding

log = logging.getLogger(__name__)

CHECK_ID = "level_bounds"
#: Directory (under the run's output directory) the per-level reports go to.
CHECKS_DIR = "checks"
SUMMARY_NAME = "summary.json"
LEVEL_SUMMARY = "level_summary.json"
CASCADE_LEVELS_CSV = "cascade_levels.csv"
#: Name of the only "level" of a non-cascade run.
FINAL_LEVEL = "final"
#: gtopt's report of the phases whose SDDP aperture list repeats a
#: hydrology (``sddp_options.aperture_dedup``), next to the status file.
APERTURE_REPEATS = "aperture_repeats.json"
APERTURE_REPEATS_CHECK_ID = "aperture_repeats"
#: A gap below ``-NEGATIVE_GAP_TOL`` is reported as LB > UB.
NEGATIVE_GAP_TOL = 1e-6


@dataclass(frozen=True)
class Level:
    """One output set to check."""

    index: int
    name: str
    results_dir: Path
    final: bool
    bounds: dict = field(default_factory=dict, compare=False)
    #: Name of the ``level_array`` entry the output was solved with, when
    #: it is not :attr:`name`.
    solved_as: str = field(default="", compare=False)


def _num(value: object) -> float | None:
    """Float of a CSV / JSON cell; ``None`` for empty, null or non-finite."""
    if value is None or value == "":
        return None
    try:
        out = float(str(value))
    except ValueError:
        return None
    return out if math.isfinite(out) else None


def _bounds_of(row: dict) -> dict:
    """The bound keys of a ``level_summary.json`` / CSV row."""
    converged = row.get("converged")
    if isinstance(converged, str):
        converged = _num(converged)
    return {
        "iterations": _num(row.get("iterations")),
        "lower_bound": _num(row.get("lower_bound")),
        "upper_bound": _num(row.get("upper_bound")),
        "gap": _num(row.get("gap")),
        "converged": None if converged is None else bool(converged),
    }


def read_cascade_levels(out_dir: Path) -> list[dict]:
    """Rows of ``<out>/cascade_levels.csv`` (empty when absent)."""
    path = out_dir / CASCADE_LEVELS_CSV
    if not path.is_file():
        return []
    try:
        with path.open(encoding="utf-8", newline="") as fh:
            return list(csv.DictReader(fh))
    except (OSError, csv.Error) as exc:
        log.warning("cannot read %s: %s", path, exc)
        return []


def read_level_summary(level_dir: Path) -> dict | None:
    """``<level_dir>/level_summary.json``, or ``None``."""
    path = level_dir / LEVEL_SUMMARY
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        log.warning("cannot read %s: %s", path, exc)
        return None
    return data if isinstance(data, dict) else None


def intermediate_levels(out_dir: Path) -> list[Level]:
    """The intermediate level dirs written so far (``<out>/<name>/`` with a
    ``level_summary.json``), in level order.  The summary is written after
    the level's output, so a level listed here is complete."""
    levels: list[Level] = []
    if not out_dir.is_dir():
        return levels
    for sub in sorted(p for p in out_dir.iterdir() if p.is_dir()):
        summary = read_level_summary(sub)
        if summary is None:
            continue
        idx = summary.get("level")
        levels.append(
            Level(
                index=int(idx) if isinstance(idx, int) else len(levels),
                name=str(summary.get("name") or sub.name),
                results_dir=sub,
                final=False,
                bounds=_bounds_of(summary),
            )
        )
    levels.sort(key=lambda lv: (lv.index, lv.name))
    return levels


def discover_levels(out_dir: Path) -> list[Level]:
    """Every output set of the run in *out_dir*, in level order.

    The intermediate levels come from their ``level_summary.json``; the
    final output (``<out>`` itself) is named after the last row of
    ``cascade_levels.csv`` (with its bounds) or :data:`FINAL_LEVEL` when
    the run is not a cascade."""
    levels = intermediate_levels(out_dir)
    rows = read_cascade_levels(out_dir)
    seen = {lv.name for lv in levels}
    if rows:
        last = rows[-1]
        name = solved_as = str(last.get("name") or FINAL_LEVEL)
        idx = _num(last.get("level"))
        if name in seen:
            # The last finished level was an intermediate one (the cascade
            # stopped early): the base dir holds the caller's final output.
            name = FINAL_LEVEL
        levels.append(
            Level(
                index=int(idx) if idx is not None else len(levels),
                name=name,
                results_dir=out_dir,
                final=True,
                bounds=_bounds_of(last) if name != FINAL_LEVEL else {},
                solved_as=solved_as,
            )
        )
    else:
        levels.append(
            Level(index=len(levels), name=FINAL_LEVEL, results_dir=out_dir, final=True)
        )
    return levels


def own_level(results_dir: Path) -> Level:
    """The level whose output *results_dir* itself holds: an intermediate
    level (it has a ``level_summary.json``), else the final output."""
    summary = read_level_summary(results_dir)
    if summary is None:
        return discover_levels(results_dir)[-1]
    idx = summary.get("level")
    return Level(
        index=int(idx) if isinstance(idx, int) else 0,
        name=str(summary.get("name") or results_dir.name),
        results_dir=results_dir,
        final=False,
        bounds=_bounds_of(summary),
    )


def _level_position(planning: dict, level: Level, arr: list[dict]) -> int | None:
    """Index in ``level_array`` of the entry *level* was solved with."""
    names = [str(lv.get("name", f"level_{i}")) for i, lv in enumerate(arr)]
    for name in (level.name, level.solved_as):
        if name in names:
            return names.index(name)
    if level.name != FINAL_LEVEL:
        return level.index if 0 <= level.index < len(arr) else None
    # The final output of a cascade is that of its last active level.
    if str((planning.get("options", {}) or {}).get("method")) != "cascade":
        return None
    active = [i for i, lv in enumerate(arr) if lv.get("active") not in (False, 0)]
    return active[-1] if active else None


def _level_system(level_row: dict, case_dirs: Iterable[Path]) -> dict | None:
    """``system`` of the level's own ``system_file`` (``None`` without one,
    or when the file is not there any more: a warning says so)."""
    name = level_row.get("system_file")
    if not name:
        return None
    for path in (d / str(name) for d in case_dirs):
        found = resolve_json_path(path)
        if not found.is_file():
            continue
        try:
            system = load_case_planning(found).get("system")
        except (OSError, ValueError) as exc:
            log.warning("cannot read %s: %s", found, exc)
            break
        return system if isinstance(system, dict) else None
    log.warning(
        "level %s was solved with its own system file %s, which is not "
        "available: its elements are checked with the data of the base case",
        level_row.get("name"),
        name,
    )
    return None


def level_planning(
    planning: dict, level: Level, case_dirs: Iterable[Path] = ()
) -> dict:
    """*planning* with the model options *level* was solved with, and with
    the elements of the level's own ``system_file`` when it has one that
    is found in one of *case_dirs*.

    The cascade merges ``level_array[k].model_options`` into the base
    options for ``k = 0 .. i`` (cumulative inheritance, the default) or
    only ``k = i`` (``model_options_inherit = "base"``).  A level not
    found in the ``level_array`` gets *planning* unchanged."""
    opts = planning.get("options", {}) or {}
    cascade = opts.get("cascade_options", {}) or {}
    arr = cascade.get("level_array", []) or []
    pos = _level_position(planning, level, arr)
    if pos is None:
        return planning
    inherit = str(cascade.get("model_options_inherit") or "cumulative")
    chain = arr[pos : pos + 1] if inherit == "base" else arr[: pos + 1]
    out = copy.copy(planning)
    new_opts = dict(opts)
    mopts = dict(new_opts.get("model_options", {}) or {})
    for lv in chain:
        mopts.update(lv.get("model_options", {}) or {})
    new_opts["model_options"] = mopts
    out["options"] = new_opts
    system = _level_system(arr[pos], case_dirs)
    if system is not None:
        out["system"] = system
    return out


def check_level_bounds(level: Level) -> tuple[list[Finding], dict]:
    """LB / UB / gap / convergence of *level* (no finding without bounds).

    Not converged is a WARNING; LB > UB (negative gap) is INFO: it is
    expected with inherited / foreign boundary cuts and never blocks."""
    b = level.bounds
    if not b or (b.get("lower_bound") is None and b.get("upper_bound") is None):
        return [], {}
    lb, ub, gap = b.get("lower_bound"), b.get("upper_bound"), b.get("gap")

    def _fmt(x: float | None) -> str:
        return "n/a" if x is None else f"{x:.6g}"

    text = (
        f"level {level.name}: LB {_fmt(lb)} UB {_fmt(ub)} gap {_fmt(gap)}"
        f" ({_fmt(b.get('iterations'))} iteration(s))"
    )
    findings = []
    if b.get("converged") is False:
        findings.append(Finding(CHECK_ID, "WARNING", f"{text}: not converged"))
        status = "NOT_CONVERGED"
    elif gap is not None and gap < -NEGATIVE_GAP_TOL:
        findings.append(
            Finding(
                CHECK_ID,
                "INFO",
                f"{text}: LB > UB (expected with inherited or boundary cuts)",
            )
        )
        status = "LB_ABOVE_UB"
    else:
        findings.append(Finding(CHECK_ID, "INFO", text))
        status = "OK"
    return findings, {**b, "status": status}


def check_aperture_repeats(level: Level) -> tuple[list[Finding], dict]:
    """Phases of *level* whose SDDP aperture list repeats a hydrology.

    Reads ``<level output>/aperture_repeats.json`` (written by gtopt only
    when a phase repeats; no file, no finding).  Repeating a hydrology is a
    modelling problem of the case, not a gtopt failure: a WARNING names the
    phases, with a stronger line for those where every aperture is the same
    hydrology (the backward pass sees no uncertainty there)."""
    path = level.results_dir / APERTURE_REPEATS
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return [], {}
    phases = [p for p in data.get("phases", []) if isinstance(p, dict)]
    if not phases:
        return [], {}
    collapsed = [p for p in phases if int(p.get("distinct", 0)) <= 1]
    worst = max(int(p.get("max_multiplicity", 1)) for p in phases)
    names = ", ".join(str(p.get("phase")) for p in phases[:12])
    more = "" if len(phases) <= 12 else f" (+{len(phases) - 12} more)"
    findings = [
        Finding(
            APERTURE_REPEATS_CHECK_ID,
            "WARNING",
            f"level {level.name}: {len(phases)} phase(s) with repeated "
            f"apertures (phases {names}{more}; largest group {worst}). "
            "Repeating a hydrology is a modelling problem of the case, not a "
            "gtopt failure: use distinct hydrologies, or explicit "
            "probabilities instead of repeats.",
        )
    ]
    if collapsed:
        cnames = ", ".join(str(p.get("phase")) for p in collapsed[:12])
        cmore = "" if len(collapsed) <= 12 else f" (+{len(collapsed) - 12} more)"
        findings.append(
            Finding(
                APERTURE_REPEATS_CHECK_ID,
                "WARNING",
                f"level {level.name}: in {len(collapsed)} phase(s) every "
                f"aperture is the same hydrology (phases {cnames}{cmore}): "
                "the backward pass sees no uncertainty there.",
            )
        )
    indicator = {
        "status": "COLLAPSED" if collapsed else "REPEATED",
        "phases": len(phases),
        "collapsed": len(collapsed),
        "max_multiplicity": worst,
    }
    return findings, indicator


def level_report_path(out_dir: Path, level: Level) -> Path:
    """``<out>/checks/<level name>.json``."""
    safe = "".join(c if c.isalnum() or c in "-_." else "_" for c in level.name)
    return out_dir / CHECKS_DIR / f"{safe or 'level'}.json"


def compact_entry(level: Level, summary: dict) -> dict:
    """The per-level entry of ``checks/summary.json``."""
    entry: dict = {
        "level": level.index,
        "name": level.name,
        "dir": str(level.results_dir),
        "final": level.final,
        "ok": summary.get("ok"),
        "counts": summary.get("counts", {}),
    }
    for key in (
        "negative_duals",
        "hydro_negative_lmp",
        "battery_simultaneity",
        "fictitious_losses",
        "loss_thermal_cost_exposure",
        "negative_lmp_impacts",
        "loss_arbitrage",
        "spill_below_vmax",
        "level_bounds",
        APERTURE_REPEATS_CHECK_ID,
    ):
        value = summary.get(key)
        if isinstance(value, dict):
            entry[key] = {
                k: value[k]
                for k in (
                    "status",
                    "message",
                    "neg_cells",
                    "pct_hours",
                    "hits",
                    "fictitious",
                    "lines",
                    "fictitious_mwh",
                    "lower_bound",
                    "upper_bound",
                    "gap",
                    "converged",
                )
                if k in value
            }
            mag = value.get("magnitude")
            if isinstance(mag, dict) and "min" in mag:
                entry[key]["min"] = mag["min"]
    entry["warnings"] = sorted(
        check
        for check, sev in (summary.get("checks") or {}).items()
        if sev in ("WARNING", "CRITICAL")
    )
    return entry


def compact_line(entry: dict) -> str:
    """One line per level for the console."""
    parts = [f"[{entry['name']}]"]
    neg = entry.get("negative_duals") or {}
    if neg.get("neg_cells") is not None:
        lowest = neg.get("min")
        low_txt = f", min {lowest:.4g} USD/MWh" if lowest is not None else ""
        parts.append(f"negative LMP {neg['neg_cells']} bus-block(s){low_txt}")
    bounds = entry.get("level_bounds") or {}
    if bounds.get("gap") is not None:
        parts.append(f"gap {bounds['gap']:.3g} ({bounds.get('status', '')})")
    counts = entry.get("counts") or {}
    parts.append(
        f"{counts.get('CRITICAL', 0)} critical, {counts.get('WARNING', 0)} warning(s)"
    )
    if entry.get("warnings"):
        parts.append("warn: " + ", ".join(entry["warnings"]))
    return " | ".join(parts)


def write_levels_summary(out_dir: Path, entries: list[dict]) -> Path:
    """Write ``<out>/checks/summary.json`` (one entry per level)."""
    path = out_dir / CHECKS_DIR / SUMMARY_NAME
    path.parent.mkdir(parents=True, exist_ok=True)
    ok = all(e.get("ok") is not False for e in entries)
    payload = {"ok": ok, "levels": entries}
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return path
