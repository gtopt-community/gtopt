# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt input from the daily line risk: ``LineCommitment.status_cost``.

``status_cost[l, b] = K * R[l, d(b)]`` [$/h while the line stays closed],
``d(b)`` = the day block ``b`` starts in (blocks are consecutive hours
from local midnight of the first day).  The schedule is written in
gtopt's long layout ``scenario,stage,block,uid,value`` (``uid`` = the
LineCommitment uid) as ``<out>/LineCommitment/<prefix>_status_cost.<fmt>``
through :func:`dlr2gtopt._emit.write_long`, and a JSON snippet with the
``line_commitment_array`` entries that reference it.
"""

from __future__ import annotations

import csv
import json
import logging
import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from datetime import date
from pathlib import Path
from typing import Any

import numpy as np

from dlr2gtopt._emit import Block, write_long
from gtopt_wildfire._risk import SpanRisk

logger = logging.getLogger("gtopt_wildfire")

MISSING = ("hold", "zero", "error")


@dataclass(frozen=True)
class Commitment:
    """The LineCommitment row of one risk line."""

    uid: int
    name: str
    line: str


def block_days(blocks: Sequence[Block]) -> list[int]:
    """Day index (0-based) each block starts in."""
    return [b.start // 24 for b in blocks]


def fill_missing(row: Sequence[float], policy: str, line: str) -> list[float]:
    """Days without danger data: ``hold`` the last known value (the first
    known one before it), ``zero``, or ``error``."""
    if policy not in MISSING:
        raise ValueError(f"missing policy must be one of {MISSING}")
    vals = list(row)
    gaps = [i for i, v in enumerate(vals) if math.isnan(v)]
    if not gaps:
        return vals
    if policy == "error":
        raise ValueError(f"line {line}: no danger data on day(s) {gaps}")
    if policy == "zero" or all(math.isnan(v) for v in vals):
        if policy == "hold":
            logger.warning("line %s: no danger data on any day; status_cost 0", line)
        return [0.0 if math.isnan(v) else v for v in vals]
    logger.warning("line %s: holding risk over days without data %s", line, gaps)
    first = next(v for v in vals if not math.isnan(v))
    last = first
    for i, v in enumerate(vals):
        if math.isnan(v):
            vals[i] = last
        else:
            last = v
    return vals


def status_cost_matrix(
    line_risk: Mapping[str, Sequence[float]],
    commitments: Sequence[Commitment],
    blocks: Sequence[Block],
    k_price: float,
    missing: str = "hold",
) -> np.ndarray:
    """``(blocks, lines)`` matrix of ``K * R[l, d(b)]``."""
    if k_price < 0:
        raise ValueError("K must be >= 0 (status_cost must be non-negative)")
    days = block_days(blocks)
    n_days = max(len(r) for r in line_risk.values()) if line_risk else 0
    if days and max(days) >= n_days:
        raise ValueError(f"blocks span {max(days) + 1} days, the risk only {n_days}")
    out = np.zeros((len(blocks), len(commitments)))
    for j, c in enumerate(commitments):
        row = fill_missing(line_risk[c.line], missing, c.line)
        out[:, j] = [k_price * row[d] for d in days]
    return out


def emit(
    out_dir: Path,
    line_risk: Mapping[str, Sequence[float]],
    commitments: Sequence[Commitment],
    blocks: Sequence[Block],
    *,
    k_price: float,
    prefix: str = "wildfire",
    fmt: str = "parquet",
    missing: str = "hold",
    scenario: int = 1,
    gtopt_line: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    """Write the schedule and ``<prefix>_line_commitment.json``; return it."""
    values = status_cost_matrix(line_risk, commitments, blocks, k_price, missing)
    name = f"{prefix}_status_cost"
    write_long(
        out_dir / "LineCommitment" / f"{name}.{fmt}",
        blocks,
        [c.uid for c in commitments],
        values,
        scenario,
    )
    rows = [
        {
            "uid": c.uid,
            "name": c.name,
            "line": (gtopt_line or {}).get(c.line, c.line),
            "status_cost": name,
        }
        for c in commitments
    ]
    snippet = {"system": {"line_commitment_array": rows}}
    (out_dir / f"{prefix}_line_commitment.json").write_text(
        json.dumps(snippet, indent=2) + "\n", encoding="utf-8"
    )
    return snippet


def write_tables(
    out_dir: Path,
    risks: Sequence[SpanRisk],
    line_risk: Mapping[str, Sequence[float]],
    days: Sequence[date],
    prefix: str = "wildfire",
) -> None:
    """``<prefix>_span_risk.csv`` (long) and ``<prefix>_line_risk.csv``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    with (out_dir / f"{prefix}_span_risk.csv").open(
        "w", newline="", encoding="utf-8"
    ) as f:
        w = csv.writer(f)
        w.writerow(
            ["line", "span", "date", "length_m", "class", "class_weight"]
            + ["danger_source", "danger_value", "danger", "g", "risk"]
        )
        for r in risks:
            for d, cell, v in zip(days, r.danger, r.risk):
                w.writerow(
                    [r.geom.line, r.geom.span, d.isoformat()]
                    + [f"{r.geom.length_m:.1f}", r.cls.cls, r.cls.weight]
                    + (
                        ["", "", "", ""]
                        if cell is None
                        else [cell.source, f"{cell.value:.3f}", cell.level, cell.g]
                    )
                    + ["" if math.isnan(v) else f"{v:.6f}"]
                )
    with (out_dir / f"{prefix}_line_risk.csv").open(
        "w", newline="", encoding="utf-8"
    ) as f:
        w = csv.writer(f)
        w.writerow(["line", *[d.isoformat() for d in days]])
        for line, row in line_risk.items():
            w.writerow([line, *["" if math.isnan(v) else f"{v:.6f}" for v in row]])
