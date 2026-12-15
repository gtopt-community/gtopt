# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""SDDP convergence summary of a run, from its ``solver_status.json``.

``history`` holds one entry per training iteration (plus the simulation
pass): lower / upper bound, gap and iteration time.  The summary gives
the iterations run, the first iteration whose gap is within a tolerance,
the final bounds, the wall time, and flags a negative gap (LB > UB),
which a hot start from cuts of another system can produce.
"""

from __future__ import annotations

import math
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_shared.status import read_status

STATUS_FILE = "solver_status.json"


@dataclass
class RunSummary:  # pylint: disable=too-many-instance-attributes
    """Convergence figures of one SDDP run."""

    label: str
    iterations: int = 0
    lower_bound: float = float("nan")
    #: master value of the last iteration before the ``best`` running
    #: max (``lower_bound_mode``; NaN for runs that predate it)
    lower_bound_raw: float = float("nan")
    upper_bound: float = float("nan")
    gap: float = float("nan")
    converged: bool = False
    elapsed_s: float = float("nan")
    iteration_s: float = float("nan")
    first_within_tol: int | None = None
    negative_gap: bool = False
    min_gap: float = float("nan")
    status: str = ""
    #: boundary-cut corrected gap of the last iteration (boundary cuts only)
    corrected_gap: float = float("nan")
    wall_s: float | None = None  #: measured by the workflow (process time)
    history: list[dict[str, Any]] = field(default_factory=list)

    def row(self) -> dict[str, Any]:
        """Flat row for a comparison table (no history)."""
        out = asdict(self)
        out.pop("history")
        return out


def _f(v: Any) -> float:
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    return float("nan")


def summarize_status(
    status: dict[str, Any], label: str, tol: float = 1e-3
) -> RunSummary:
    """Summarise a parsed ``solver_status.json``."""
    hist = [h for h in status.get("history", []) or [] if isinstance(h, dict)]
    out = RunSummary(label=label, history=hist)
    out.status = str(status.get("status", ""))
    out.elapsed_s = _f(status.get("elapsed_s"))
    out.converged = bool(status.get("converged", False))
    out.lower_bound = _f(status.get("lower_bound"))
    out.lower_bound_raw = _f(status.get("lower_bound_raw"))
    out.upper_bound = _f(status.get("upper_bound"))
    out.gap = _f(status.get("gap"))
    if hist:
        out.iterations = len(hist)
        last = hist[-1]
        out.lower_bound = _f(last.get("lower_bound"))
        out.lower_bound_raw = _f(last.get("lower_bound_raw"))
        out.upper_bound = _f(last.get("upper_bound"))
        out.gap = _f(last.get("gap"))
        bd = last.get("boundary")
        if isinstance(bd, dict):
            out.corrected_gap = _f(bd.get("corrected_gap"))
        out.iteration_s = sum(_f(h.get("iteration_s")) for h in hist)
        gaps = []
        for k, h in enumerate(hist, start=1):
            lb, ub = _f(h.get("lower_bound")), _f(h.get("upper_bound"))
            gap = _f(h.get("gap"))
            if (
                math.isfinite(lb)
                and math.isfinite(ub)
                and lb > ub + 1e-9 * max(1.0, abs(ub))
            ):
                out.negative_gap = True
            if math.isfinite(gap):
                gaps.append(gap)
                if out.first_within_tol is None and abs(gap) <= tol:
                    out.first_within_tol = k
        out.min_gap = min(gaps) if gaps else float("nan")
    return out


def read_run(out_dir: str | Path, label: str, tol: float = 1e-3) -> RunSummary:
    """Summary of the run in ``out_dir`` (empty when no status file)."""
    path = Path(out_dir) / STATUS_FILE
    if not path.is_file():
        return RunSummary(label=label, status="missing")
    # The shared tolerant reader: size cap, regular files only, never
    # raises on a half-written or malformed document.
    status = read_status(path)
    if status is None:
        return RunSummary(label=label, status="unreadable")
    return summarize_status(status, label, tol)


def history_frame(runs: list[RunSummary]) -> pd.DataFrame:
    """Long frame ``run, iteration, lower_bound(_raw), upper_bound, gap, time``."""
    rows = []
    for run in runs:
        for k, h in enumerate(run.history, start=1):
            rows.append(
                {
                    "run": run.label,
                    "iteration": k,
                    "lower_bound": _f(h.get("lower_bound")),
                    "lower_bound_raw": _f(h.get("lower_bound_raw")),
                    "upper_bound": _f(h.get("upper_bound")),
                    "gap": _f(h.get("gap")),
                    "cuts_added": h.get("cuts_added"),
                    "iteration_s": _f(h.get("iteration_s")),
                }
            )
    return pd.DataFrame(
        rows,
        columns=[
            "run",
            "iteration",
            "lower_bound",
            "lower_bound_raw",
            "upper_bound",
            "gap",
            "cuts_added",
            "iteration_s",
        ],
    )


def comparison_frame(runs: list[RunSummary]) -> pd.DataFrame:
    """One row per run (no history)."""
    return pd.DataFrame([r.row() for r in runs])
