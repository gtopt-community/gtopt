"""Run gtopt on a cell and compare it with the scipy reference.

``GTOPT_BIN`` names the binary (never a PATH lookup; see the project
# instructions
"Compiled gtopt only").  :func:`gtopt_supports_lng_econ` tells whether
that binary has the ``surplus_mode`` field (the LNG branch); the pytest
suite skips the gtopt side otherwise.
"""

from __future__ import annotations

import json
import math
import os
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_lng_econ.lp_ref import Interval, Result, dual_intervals, solve
from gtopt_lng_econ.model import Case, to_planning
from gtopt_lng_econ.outputs import line_losses, read_result

#: Relative tolerance of a gtopt vs reference comparison.
REL_TOL = 1.0e-5
#: Absolute tolerance of a price / quantity comparison.
ABS_TOL = 1.0e-3


def gtopt_bin() -> Path | None:
    """The binary of ``GTOPT_BIN`` when it is a file, else None."""
    env = os.environ.get("GTOPT_BIN", "")
    return Path(env) if env and Path(env).is_file() else None


def gtopt_supports_lng_econ(binary: Path | None = None) -> bool:
    """True when the binary parses ``LngTerminal.surplus_mode``."""
    binary = binary or gtopt_bin()
    if binary is None:
        return False
    with binary.open("rb") as fh:
        return b"surplus_mode" in fh.read()


def run_gtopt(
    planning: dict[str, Any],
    workdir: Path,
    solver: str = "highs",
    extra: list[str] | None = None,
) -> Path:
    """Write ``planning`` to ``workdir`` and solve it; return the output dir.

    Core dumps on (``ulimit -c unlimited``), no time limit.
    """
    binary = gtopt_bin()
    if binary is None:
        raise RuntimeError("GTOPT_BIN is not set to a gtopt binary")
    workdir.mkdir(parents=True, exist_ok=True)
    (workdir / "planning.json").write_text(json.dumps(planning), encoding="utf-8")
    args = " ".join(extra or [])
    proc = subprocess.run(  # noqa: S603 - argument list, binary from GTOPT_BIN
        [
            "/bin/bash",
            "-c",
            f'ulimit -c unlimited; exec "{binary}" planning.json '
            f"--solver {solver} {args}",
        ],
        cwd=workdir,
        capture_output=True,
        text=True,
        check=False,
    )
    (workdir / "gtopt.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
    return workdir / "output"


def solver_status(outdir: Path) -> dict[str, Any]:
    """``solver_status.json`` of an output directory ({} if absent)."""
    path = outdir / "solver_status.json"
    if not path.exists():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    return data if isinstance(data, dict) else {}


@dataclass
class Comparison:
    """Differences between a gtopt result and the reference."""

    mismatches: list[str] = field(default_factory=list)
    #: SDDP prices inside the phase-local but outside the monolithic
    #: dual interval (decomposition: the incoming state is fixed).
    notes: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """No mismatch."""
        return not self.mismatches


def _close(a: float, b: float) -> bool:
    return math.isclose(a, b, rel_tol=REL_TOL, abs_tol=ABS_TOL)


Intervals = dict[str, dict[str, list[Interval]]]


def _inside(value: float, span: Interval) -> bool:
    lo, hi = span
    return lo - ABS_TOL - REL_TOL * abs(lo) <= value <= hi + ABS_TOL + REL_TOL * abs(hi)


def _span(span: Interval) -> str:
    return f"[{span[0]:.4f}, {span[1]:.4f}]"


def compare(
    ref: Result,
    got: Result,
    fields: tuple[str, ...],
    objective: float | None = None,
    intervals: Intervals | None = None,
) -> Comparison:
    """Compare ``got`` to ``ref`` on the objective and ``fields``.

    A field with ``intervals`` (``lmp``, ``value``: see
    :func:`~.lp_ref.dual_intervals`) passes when the gtopt value lies in
    the dual interval -- any optimal dual is right at a degenerate
    optimum; the others are compared point-wise.
    """
    cmp = Comparison()
    if ref.status != got.status:
        cmp.mismatches.append(f"status {got.status} ≠ {ref.status}")
        return cmp
    if ref.status != "optimal":
        return cmp
    obj = got.objective if objective is None else objective
    if not math.isclose(obj, ref.objective, rel_tol=REL_TOL, abs_tol=1e-2):
        cmp.mismatches.append(f"objective {obj:.4f} ≠ {ref.objective:.4f} USD")
    for name in fields:
        rmap: dict[str, list[Any]] = getattr(ref, name)
        gmap: dict[str, list[Any]] = getattr(got, name)
        spans = (intervals or {}).get(name)
        for key, rvals in rmap.items():
            gvals = gmap.get(key, [])
            for i, rv in enumerate(rvals):
                gv = gvals[i] if i < len(gvals) else None
                if rv is None and gv is None:
                    continue
                if spans is not None and gv is not None:
                    span = spans[key][i]
                    if not _inside(float(gv), span):
                        cmp.mismatches.append(f"{name}.{key}[{i}] {gv} ∉ {_span(span)}")
                    continue
                if rv is None or gv is None or not _close(float(gv), float(rv)):
                    cmp.mismatches.append(f"{name}.{key}[{i}] {gv} ≠ {rv}")
    return cmp


def phantom_losses(
    case: Case, outdir: Path, planning: dict[str, Any], rel_slack: float = 0.1
) -> list[str]:
    """Losses above the physical ``R f² / V²`` (PWL slack), per line/block.

    ``rel_slack`` × the loss at the rating bounds the PWL approximation
    error; anything above it is a phantom loss.
    """
    losses = line_losses(outdir, planning)
    got = read_result(outdir, planning, fields=("line_flow",))
    out = []
    for ln in case.lines:
        lmax = ln.r * ln.tmax**2 / ln.kv**2
        for b, loss in enumerate(losses.get(ln.name, [])):
            f = got.line_flow.get(ln.name, [0.0] * (b + 1))[b]
            phys = ln.r * f**2 / ln.kv**2
            if loss > phys + rel_slack * lmax + 1e-6:
                out.append(
                    f"{ln.name}[{b}] loss {loss:.3f} MW > physical {phys:.3f} MW "
                    f"(flow {f:.3f} MW)"
                )
    return out


def check_cell_case(
    case: Case,
    workdir: Path,
    fields: tuple[str, ...],
    method: str = "monolithic",
    solver: str = "highs",
    ref_objective: float | None = None,
) -> tuple[Result, Result, Comparison, dict[str, Any]]:
    """Solve ``case`` with gtopt and compare it with the reference.

    ``ref_objective`` replaces the reference objective, e.g. by the gtopt
    monolithic one for a lossy network (the scipy reference is lossless).
    """
    planning = to_planning(case, method)
    outdir = run_gtopt(planning, workdir, solver)
    got = read_result(outdir, planning, require=fields)
    status = solver_status(outdir)
    ref = solve(case)
    if ref_objective is not None:
        ref.objective = ref_objective
    objective = None
    if method == "sddp" and "upper_bound" in status:
        objective = float(status["upper_bound"])
    if ref.status != "optimal" or got.status != "optimal":
        return ref, got, compare(ref, got, fields, objective), status
    mono = dual_intervals(case)
    if method != "sddp":
        return ref, got, compare(ref, got, fields, objective, mono), status
    cmp = compare(ref, got, fields, objective, dual_intervals(case, got.volume))
    cmp.notes = [
        m for m in compare(ref, got, fields, objective, mono).mismatches if "∉" in m
    ]
    return ref, got, cmp, status
