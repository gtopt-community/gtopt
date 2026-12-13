# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--flowgates iterate``: grow the flowgate set from the reduced solves.

No full-network solve is needed.  Each round solves the reduced case,
reconstructs the flow of every limited line inside a reduction group from
the reduced solution (:func:`~ose2gtopt.intra_limits.flowgate_terms`: the
reduced line flows plus the injections moved from merged buses, exact in
the lossless DC model) and adds a flowgate for each line above its limit
in some block (beyond ``tolerance``).  It stops when no line is violated
(converged), when a solve fails or after ``max_rounds`` solves; the case
left on disk is always the one last solved.  The set it converges to is
the set of intra-group lines that bind under the reduced dispatch.
"""

from __future__ import annotations

import time
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow.parquet as pq

from ose2gtopt.builder import CaseBuild
from ose2gtopt.intra_limits import (
    FlowgateContext,
    _cap,
    flowgate_terms,
    intra_group_flowgates,
    line_ptdf_rows,
)

__all__ = [
    "FlowgateIteration",
    "FlowgateRound",
    "Violation",
    "find_violations",
    "iterate_flowgates",
    "read_solution",
]

#: (element, attribute) of a flowgate term -> (results class dir, file stem)
RESULT_FILES: dict[tuple[str, str], tuple[str, str]] = {
    ("line", "flow"): ("Line", "flow_sol"),
    ("generator", "generation"): ("Generator", "generation_sol"),
    ("demand", "load"): ("Demand", "load_sol"),
    ("battery", "charge"): ("Battery", "finp_sol"),
    ("battery", "discharge"): ("Battery", "fout_sol"),
}

#: (scenario, stage, block)
Key = tuple[int, int, int]

#: smallest excess [MW] reported as a violation
_MIN_EXCESS = 0.1


@dataclass
class Violation:
    """An intra-group line above its limit in the reduced solution."""

    line: str
    uid: int
    #: (scenario, stage, block) cells above the limit
    blocks: int
    #: largest flow above the limit [MW]
    excess_max: float
    #: the same over the limit of that cell
    excess_share: float


@dataclass
class FlowgateRound:
    """One solve of :func:`iterate_flowgates`."""

    round: int
    #: lines with flowgates in this solve
    gated: int
    rc: int
    seconds: float
    #: limited intra-group lines checked (not gated)
    checked: int = 0
    violations: list[Violation] = field(default_factory=list)
    #: largest reconstructed excess [MW] of a gated line (pruning, losses)
    gated_excess_max: float = 0.0
    #: lines given a flowgate for the next round
    added: list[str] = field(default_factory=list)


@dataclass
class FlowgateIteration:
    """What ``--flowgates iterate`` did."""

    tolerance: float
    max_rounds: int
    converged: bool = False
    rounds: list[FlowgateRound] = field(default_factory=list)
    #: lines with flowgates in the last solve
    lines: list[str] = field(default_factory=list)


def read_solution(results: Path) -> dict[str, dict[Key, float]]:
    """``"<element>(<uid>).<attribute>"`` -> value per (scenario, stage, block).

    Raises ``FileNotFoundError`` without line flows: an empty solution
    would read as "no violation".
    """
    out: dict[str, dict[Key, float]] = {}
    for (element, attr), (cls, stem) in RESULT_FILES.items():
        # a file, or a directory of partitions (gtopt writes either)
        path = results / cls / f"{stem}.parquet"
        if not path.exists():
            continue
        cols = pq.read_table(path).to_pydict()
        scen = cols.get("scenario") or [1] * len(cols["uid"])
        for sc, st, bl, uid, val in zip(
            scen, cols["stage"], cols["block"], cols["uid"], cols["value"]
        ):
            term = f"{element}({int(uid)}).{attr}"
            out.setdefault(term, {})[(int(sc), int(st), int(bl))] = float(val)
    if not any(t.startswith("line(") for t in out):
        raise FileNotFoundError(f"no line flows in {results / 'Line'}")
    return out


def _flow_matrix(
    build: CaseBuild,
    ctx: FlowgateContext,
    uids: list[int],
    solution: Mapping[str, Mapping[Key, float]],
) -> tuple[list[int], list[Key], np.ndarray]:
    """Reconstructed flows: (line uids, cells, matrix line x cell) [MW]."""
    keys = sorted({k for vals in solution.values() for k in vals})
    col = {k: j for j, k in enumerate(keys)}
    terms = sorted(solution)
    tidx = {t: i for i, t in enumerate(terms)}
    values = np.zeros((len(terms), len(keys)))
    for t, vals in solution.items():
        for k, v in vals.items():
            values[tidx[t], col[k]] = v
    system = build.planning["system"]
    reduced = [ln for ln in system.get("line_array", []) if ln["bus_a"] != ln["bus_b"]]
    rows = line_ptdf_rows(ctx.full.buses, ctx.full.lines.values(), uids)
    found = [uid for uid in uids if uid in rows]
    coef = np.zeros((len(found), len(terms)))
    for i, uid in enumerate(found):
        for t, a in flowgate_terms(
            build, ctx.full, rows[uid], reduced, injections=True
        ).items():
            if t in tidx:
                coef[i, tidx[t]] = a
    return found, keys, coef @ values


def _excess(
    ctx: FlowgateContext, uid: int, keys: list[Key], flows: np.ndarray
) -> tuple[np.ndarray, np.ndarray]:
    """Flow above the limit [MW] and the limit, per cell (0 / inf when out)."""
    ln = ctx.full.lines[uid]
    excess = np.zeros(len(keys))
    limit = np.full(len(keys), np.inf)
    for j, (_sc, st, bl) in enumerate(keys):
        fld = "tmax_ab" if flows[j] >= 0 else "tmax_ba"
        cap = _cap(ctx.full, ln, fld, st, bl)
        if cap is not None:
            limit[j] = cap
            excess[j] = abs(flows[j]) - cap
    return excess, limit


def find_violations(
    build: CaseBuild,
    ctx: FlowgateContext,
    solution: Mapping[str, Mapping[Key, float]],
    tolerance: float,
) -> tuple[list[Violation], float, int]:
    """Ungated limited intra-group lines above ``(1 + tolerance) * limit``.

    Returns the violations (largest excess first), the largest
    reconstructed excess of a gated line and the number of lines checked.
    """
    cands = ctx.candidates()
    gated = sorted(u for u in ctx.gated if u in ctx.full.lines)
    uids, keys, flows = _flow_matrix(build, ctx, cands + gated, solution)
    gset = set(gated)
    out: list[Violation] = []
    gated_max = 0.0
    for i, uid in enumerate(uids):
        excess, limit = _excess(ctx, uid, keys, flows[i])
        if uid in gset:
            gated_max = max(gated_max, float(np.max(excess, initial=0.0)))
            continue
        bad = excess > np.maximum(tolerance * limit, _MIN_EXCESS)
        if bad.any():
            j = int(np.argmax(np.where(bad, excess, -np.inf)))
            out.append(
                Violation(
                    line=str(ctx.full.lines[uid]["name"]),
                    uid=uid,
                    blocks=int(bad.sum()),
                    excess_max=round(float(excess[j]), 3),
                    excess_share=round(float(excess[j] / limit[j]), 4)
                    if limit[j] > 0
                    else float("inf"),
                )
            )
    out.sort(key=lambda v: -v.excess_max)
    return out, round(gated_max, 3), len(cands)


def iterate_flowgates(
    build: CaseBuild,
    ctx: FlowgateContext,
    *,
    write: Callable[[], Any],
    solve: Callable[[int], tuple[int, Path]],
    max_rounds: int = 6,
    tolerance: float = 0.01,
    log: Callable[[FlowgateRound], Any] | None = None,
) -> FlowgateIteration:
    """Write, solve, check and add flowgates until no line is violated.

    ``write()`` writes the case, ``solve(round)`` solves it and returns
    the solver's exit code and results directory.
    """
    if max_rounds < 1:
        raise ValueError(f"max_rounds must be >= 1, got {max_rounds}")
    if tolerance < 0:
        raise ValueError(f"the tolerance must be >= 0, got {tolerance}")
    report = FlowgateIteration(tolerance=tolerance, max_rounds=max_rounds)
    for k in range(max_rounds):
        write()
        start = time.monotonic()
        rc, results = solve(k)
        rnd = FlowgateRound(
            round=k,
            gated=len(ctx.gated),
            rc=rc,
            seconds=round(time.monotonic() - start, 1),
        )
        report.rounds.append(rnd)
        if rc == 0:
            rnd.violations, rnd.gated_excess_max, rnd.checked = find_violations(
                build, ctx, read_solution(results), tolerance
            )
            report.converged = not rnd.violations
            if rnd.violations and k + 1 < max_rounds:
                rnd.added = _add(build, ctx, (v.uid for v in rnd.violations))
        if log is not None:
            log(rnd)
        if rc != 0 or not rnd.added:
            break
    report.lines = sorted(
        str(ctx.full.lines[u]["name"]) for u in ctx.gated if u in ctx.full.lines
    )
    return report


def _add(build: CaseBuild, ctx: FlowgateContext, uids: Iterable[int]) -> list[str]:
    new = [u for u in uids if u not in ctx.gated]
    gates = intra_group_flowgates(
        build,
        ctx.full,
        ctx.group,
        new,
        source="iterate",
        prune=ctx.prune,
        injections=ctx.injections,
    )
    ctx.gated |= set(new)
    return gates.lines
