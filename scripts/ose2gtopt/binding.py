# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The binding lines of a solved gtopt case (``ose2gtopt binding-lines``).

A full-network calibration solve gives the lines whose flow reaches
their limit; ``--keep-limited-lines FILE`` then keeps their ends in a
reduced network so that they stay monitored.

A line binds in a (stage, block) when its flow reaches ``threshold``
(default 0.99) of its limit in the flow's direction.  Limits are the
line's scalar ``tmax_ab``/``tmax_ba`` or its ``Line/tmax_*.parquet``
schedule; flows are ``<results>/Line/flow_sol.parquet``.
"""

from __future__ import annotations

import csv
import json
from collections import defaultdict
from collections.abc import Mapping
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq

__all__ = ["binding_lines", "find_planning", "write_binding_lines"]


def find_planning(case_dir: Path) -> dict[str, Any]:
    """The planning JSON of a case directory (``<dir>/<dir name>.json``)."""
    own = case_dir / f"{case_dir.name}.json"
    paths = [own] if own.exists() else sorted(case_dir.glob("*.json"))
    for path in paths:
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, dict) and "system" in data and "simulation" in data:
            return data
    raise ValueError(f"no gtopt planning JSON in {case_dir}")


def _schedule(case_dir: Path, fld: str) -> dict[tuple[int, int, int], float]:
    path = case_dir / "Line" / f"{fld}.parquet"
    if not path.exists():
        return {}
    t = pq.read_table(path).to_pydict()
    return {
        (int(u), int(s), int(b)): float(v)
        for u, s, b, v in zip(t["uid"], t["stage"], t["block"], t["value"])
    }


def _limit(
    line: Mapping[str, Any],
    fld: str,
    sched: Mapping[tuple[int, int, int], float],
    stage: int,
    block: int,
) -> float | None:
    val = line.get(fld)
    if isinstance(val, str):
        return sched.get((int(line["uid"]), stage, block))
    if isinstance(val, (int, float)) and not isinstance(val, bool):
        return float(val)
    return None


def binding_lines(
    case_dir: str | Path,
    *,
    results: str | Path | None = None,
    threshold: float = 0.99,
) -> list[dict[str, Any]]:
    """``[{line, uid, binding_hours}]`` of the lines that bind, by hours."""
    case = Path(case_dir)
    res = Path(results) if results is not None else case / "results"
    planning = find_planning(case)
    lines = {int(ln["uid"]): ln for ln in planning["system"].get("line_array", [])}
    dur = {
        int(b["uid"]): float(b.get("duration", 1.0))
        for b in planning["simulation"]["block_array"]
    }
    limits = {fld: _schedule(case, fld) for fld in ("tmax_ab", "tmax_ba")}
    flow = pq.read_table(res / "Line" / "flow_sol.parquet").to_pydict()
    hours: dict[int, float] = defaultdict(float)
    for s, b, u, v in zip(flow["stage"], flow["block"], flow["uid"], flow["value"]):
        line = lines.get(int(u))
        if line is None:
            continue
        fld = "tmax_ab" if v >= 0 else "tmax_ba"
        cap = _limit(line, fld, limits[fld], int(s), int(b))
        if cap is not None and cap > 0 and abs(float(v)) >= threshold * cap:
            hours[int(u)] += dur.get(int(b), 1.0)
    return [
        {"line": lines[u]["name"], "uid": u, "binding_hours": round(h, 3)}
        for u, h in sorted(hours.items(), key=lambda kv: (-kv[1], kv[0]))
    ]


def write_binding_lines(rows: list[dict[str, Any]], path: str | Path) -> None:
    """The CSV that ``--keep-limited-lines`` reads (``line`` column)."""
    out = Path(path)
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=["line", "uid", "binding_hours"])
        writer.writeheader()
        writer.writerows(rows)
