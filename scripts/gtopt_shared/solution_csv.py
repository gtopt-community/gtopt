# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read gtopt ``solution.csv`` and report its objective in physical units.

Single source of truth for every Python consumer of ``solution.csv``
(``gtopt_results_summary``, ``gtopt_timeseries_export``, ``run_gtopt``,
the GUI service).

Objective convention
--------------------
The C++ writer (``include/gtopt/solution_csv.hpp``) emits one row per
``(scene, phase)`` cell.  ``obj_value`` is the cell objective in
**physical cost units** (LP-raw objective × ``scale_objective``) for every
planning method, and the trailing ``scale_objective`` column records the
factor.  Consumers must therefore **never** multiply ``obj_value`` again.
The total cost of a run is :func:`total_objective`, not the sum of the rows
nor the first one.

Older outputs are classified by their header (see :func:`resolve_objective`):

==========================  =================  ===========================
header                      gtopt writer       ``obj_value`` is
==========================  =================  ===========================
has ``scale_objective``     2026-11 →          physical; factor in column
has ``solve_ticks``         2026-07 → 2026-11  physical (factor unknown)
neither (incl. key,value)   → 2026-07          assumed LP-raw (see below)
==========================  =================  ===========================

``get_obj_value()`` switched to physical units on 2026-04-27 (commit
``2720feb6``), so legacy files written between 2026-04-27 and 2026-07-12
are already physical but carry no marker that distinguishes them from the
older LP-raw files; the legacy branch assumes LP-raw (the convention of
every pre-April golden and tool) — pass ``scale_objective=1`` to read such
a file as physical.
"""

from __future__ import annotations

import csv
import io
import json
import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

OBJ_VALUE = "obj_value"
SCALE_OBJECTIVE = "scale_objective"
#: Lower bound the solver gives for a cell (physical cost units like
#: ``obj_value``; empty when there is none), the gap to it and how it
#: holds (``exact`` / ``approximate``: within the solver's tolerances).
BEST_BOUND = "best_bound"
BOUND_GAP_ABS = "bound_gap_abs"
BOUND_GAP = "bound_gap"
BOUND_KIND = "bound_kind"
RELAXED_TOLERANCE = "relaxed_tolerance"
#: First column of the effort telemetry the writer appended in 2026-07,
#: after the switch to physical ``obj_value``.
_PHYSICAL_ERA_MARKER = "solve_ticks"

#: C++ default (``PlanningOptionsLP::default_scale_objective``): 1000 for
#: every method (monolithic, SDDP, cascade) since 2026-11-29.
DEFAULT_SCALE_OBJECTIVE = 1000.0

#: How the objective was interpreted (``SolutionObjective.convention``).
CONVENTION_COLUMN = "column"
CONVENTION_PHYSICAL = "physical"
CONVENTION_LEGACY_RAW = "legacy-raw"


class ScaleObjectiveMismatchError(ValueError):
    """An explicit ``scale_objective`` disagrees with the output's column."""


@dataclass(frozen=True)
class SolutionObjective:
    """The objective of a flattened ``solution.csv``.

    Attributes:
        value: Objective in physical cost units.
        raw: LP-raw objective (``value / scale_objective``), or ``None``
            when the factor is unknown.
        scale_objective: The objective scale factor, or ``None`` if unknown.
        convention: One of ``CONVENTION_*`` — how ``obj_value`` was read.
    """

    value: float
    raw: float | None
    scale_objective: float | None
    convention: str


GTOPT_VERSION = "gtopt_version"
GTOPT_REVISION = "gtopt_revision"


def format_gtopt_build(version: str | None, revision: str | None) -> str | None:
    """Render the gtopt build that wrote an output, like ``gtopt --version``.

    Mirrors ``gtopt::format_version_string`` (``include/gtopt/build_info.hpp``):
    ``"1.1.0 (v1.1.0-20-g5a4fd2ef8)"``, or just ``"1.1.0"`` for a clean build
    of the exact ``v1.1.0`` tag or when the revision is ``unknown``.  Returns
    ``None`` when *version* is missing (outputs older than these columns).
    """
    if not version:
        return None
    if not revision or revision in ("unknown", f"v{version}"):
        return version
    return f"{version} ({revision})"


def method_of(planning: Mapping[str, Any] | None) -> str | None:
    """``options.method`` of a planning (gtopt's default: ``monolithic``).

    ``None`` when *planning* is unknown or has no ``options``.
    """
    options = (planning or {}).get("options")
    if options is None:
        return None
    return str(options.get("method") or "monolithic")


def run_planning(raw: bytes) -> dict[str, Any]:
    """``options``, ``simulation`` and water rights of a ``planning.json``.

    Empty when *raw* is not a JSON object: the consumers report without
    the planning then.
    """
    try:
        doc = json.loads(raw)
    except ValueError:
        return {}
    if not isinstance(doc, dict):
        return {}
    out = {k: doc[k] for k in ("options", "simulation") if isinstance(doc.get(k), dict)}
    system = doc.get("system")
    rights = system.get("flow_right_array") if isinstance(system, dict) else None
    if rights:
        out["system"] = {"flow_right_array": rights}
    return out


def read_run_planning(out_dir: Path) -> dict[str, Any]:
    """:func:`run_planning` of the ``planning.json`` gtopt wrote in *out_dir*."""
    try:
        return run_planning((out_dir / "planning.json").read_bytes())
    except OSError:
        return {}


def planning_method(out_dir: Path) -> str | None:
    """:func:`method_of` the ``planning.json`` gtopt wrote in *out_dir*."""
    return method_of(read_run_planning(out_dir))


def cost_cells(
    cells: Sequence[Mapping[str, Any]], method: str | None = None
) -> list[Mapping[str, Any]]:
    """The ``solution.csv`` cells whose objectives add up to the total cost.

    The scenes add up (each carries its probability).  In a SDDP / cascade
    run the objective of a phase already holds the cost of the later
    phases (the future cost), so only the first cell of each scene counts;
    the phases of a monolithic run hold their own cost only and all count.
    With *method* unknown several phases are read as a SDDP run.
    """
    if method == "monolithic" or not all("phase" in cell for cell in cells):
        return list(cells)
    first: dict[Any, Mapping[str, Any]] = {}
    for cell in cells:
        first.setdefault(cell.get("scene"), cell)
    return list(first.values())


def total_objective(
    cells: Sequence[Mapping[str, Any]], method: str | None = None
) -> float | None:
    """Sum of ``obj_value`` over :func:`cost_cells`.

    ``None`` when there is no cell or one of them has no finite objective.
    """
    values = [_to_float(c.get(OBJ_VALUE)) for c in cost_cells(cells, method)]
    known = [v for v in values if v is not None]
    return sum(known) if known and len(known) == len(values) else None


def total_bound(
    cells: Sequence[Mapping[str, Any]], method: str | None = None
) -> dict[str, str]:
    """The lower-bound columns of a run, from those of its cells.

    The lower bounds add up like the objectives, so the total is a bound
    only when every cell has one; otherwise the bound columns are empty.
    Files written before the columns existed give an empty dict.
    """
    if not any(BEST_BOUND in cell for cell in cells):
        return {}
    parts = cost_cells(cells, method)
    bounds = [_to_float(c.get(BEST_BOUND)) for c in parts]
    known = [b for b in bounds if b is not None]
    total = total_objective(cells, method)
    out = dict.fromkeys((BEST_BOUND, BOUND_GAP_ABS, BOUND_GAP, BOUND_KIND), "")
    if known and len(known) == len(bounds) and total is not None:
        bound = sum(known)
        gap = max(0.0, total - bound)
        out[BEST_BOUND] = repr(bound)
        out[BOUND_GAP_ABS] = repr(gap)
        if total != 0.0 or gap == 0.0:
            out[BOUND_GAP] = repr(gap / abs(total) if total != 0.0 else 0.0)
        kinds = {c.get(BOUND_KIND) for c in parts}
        out[BOUND_KIND] = "approximate" if "approximate" in kinds else "exact"
    relaxed = [c.get(RELAXED_TOLERANCE, "") for c in parts]
    if "1" in relaxed:
        out[RELAXED_TOLERANCE] = "1"
    else:
        out[RELAXED_TOLERANCE] = "0" if all(r == "0" for r in relaxed) else ""
    return out


def parse_solution_rows(
    rows: list[list[str]], method: str | None = None
) -> dict[str, str]:
    """Flatten parsed ``solution.csv`` records into ``{column: value}``.

    Supports the current columnar layout (header + one row per cell: the
    first data row, with ``obj_value`` replaced by the total of
    :func:`total_objective`, empty when a cell has none, and the bound
    columns by those of :func:`total_bound`) and the legacy two-column
    ``key,value`` layout.
    """
    rows = [r for r in rows if r and any(f.strip() for f in r)]
    if not rows:
        return {}
    header = [f.strip() for f in rows[0]]
    if OBJ_VALUE in header and len(header) > 2:
        if len(rows) < 2:
            return {}
        cells = [
            {n: v.strip() for n, v in zip(header, row, strict=False) if n}
            for row in rows[1:]
        ]
        if len(cells) > 1:
            total = total_objective(cells, method)
            return {
                **cells[0],
                OBJ_VALUE: "" if total is None else repr(total),
                **total_bound(cells, method),
            }
        return cells[0]
    return {r[0].strip(): r[1].strip() for r in rows if len(r) >= 2}


def parse_solution_csv(text: str, method: str | None = None) -> dict[str, str]:
    """Parse ``solution.csv`` text; see :func:`parse_solution_rows`."""
    return parse_solution_rows(list(csv.reader(io.StringIO(text))), method)


def default_scale_objective(options: Mapping[str, Any] | None) -> float | None:
    """``scale_objective`` a case was solved with, from its planning options.

    Reads ``model_options.scale_objective`` (or the legacy flat
    ``scale_objective``); otherwise returns the C++ default (1000, the
    same for every method).
    Returns ``None`` when *options* is ``None``.
    """
    if options is None:
        return None
    model_options = options.get("model_options") or {}
    for src in (model_options, options):
        value = src.get(SCALE_OBJECTIVE)
        if value is not None:
            return float(value)
    return DEFAULT_SCALE_OBJECTIVE


def _to_float(value: Any) -> float | None:
    try:
        out = float(value)
    except (TypeError, ValueError):
        return None
    return out if math.isfinite(out) else None


def resolve_objective(
    solution: Mapping[str, Any],
    *,
    scale_objective: float | None = None,
    fallback_scale: float | None = None,
) -> SolutionObjective | None:
    """Return the physical objective of a flattened ``solution.csv`` row.

    Args:
        solution: ``{column: value}`` as from :func:`parse_solution_csv`.
        scale_objective: Explicit factor (e.g. a CLI ``--scale-objective``).
            For outputs with a ``scale_objective`` column it only
            *validates*: a disagreement raises
            :class:`ScaleObjectiveMismatchError` rather than silently
            reporting a cost for a differently-scaled run.  For legacy
            outputs it is the factor used to convert LP-raw to physical.
        fallback_scale: Factor to use when neither the column nor
            *scale_objective* is available (e.g. from
            :func:`default_scale_objective` on the case JSON).

    Returns ``None`` when ``obj_value`` is missing or not a finite number.
    """
    obj = _to_float(solution.get(OBJ_VALUE))
    if obj is None:
        return None

    column = _to_float(solution.get(SCALE_OBJECTIVE))
    if column is not None:
        if scale_objective is not None and not math.isclose(
            float(scale_objective), column, rel_tol=1e-9
        ):
            raise ScaleObjectiveMismatchError(
                f"scale_objective={scale_objective:g} was given, but the "
                f"solution.csv was written with scale_objective={column:g}. "
                "Its obj_value is already in physical units; drop the "
                "override (it is only needed for legacy outputs)."
            )
        raw = obj / column if column else None
        return SolutionObjective(obj, raw, column, CONVENTION_COLUMN)

    scale = scale_objective if scale_objective is not None else fallback_scale
    if _PHYSICAL_ERA_MARKER in solution:
        raw = obj / scale if scale else None
        return SolutionObjective(obj, raw, scale, CONVENTION_PHYSICAL)

    # Legacy layout: obj_value assumed LP-raw (module docstring).
    if scale is None:
        scale = DEFAULT_SCALE_OBJECTIVE
    return SolutionObjective(obj * scale, obj, scale, CONVENTION_LEGACY_RAW)
