# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Existing run outputs: line congestion and generator energy shares.

Only reads results that already exist (no solves).  A results
directory is a gtopt ``output_directory``; element names come from its
``planning.json`` when present (else from the audited case), so a run of
another case of the same system (e.g. plp_2y) can be used as long as the
names agree.
"""

from __future__ import annotations

import json
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

#: Dual magnitude below which a line is not binding.
DUAL_EPS = 1e-6


@dataclass
class RunStats:
    """Per-name shares of one run."""

    label: str
    congestion: dict[str, float] = field(
        default_factory=dict
    )  # line -> share of blocks
    energy: dict[str, float] = field(
        default_factory=dict
    )  # generator -> share of energy


def _names(planning: dict[str, Any], array: str) -> dict[int, str]:
    sys_ = planning.get("system", {}) or {}
    return {int(e["uid"]): str(e.get("name", e["uid"])) for e in sys_.get(array) or []}


def _durations(planning: dict[str, Any]) -> dict[int, float]:
    sim = planning.get("simulation", {}) or {}
    return {
        int(b.get("uid", i + 1)): float(b.get("duration", 1.0))
        for i, b in enumerate(sim.get("block_array") or [])
    }


def _table(path: Path, columns: list[str]) -> Any:
    # pylint: disable-next=import-outside-toplevel
    import pyarrow.dataset as ds

    return ds.dataset(path, partitioning="hive").to_table(columns=columns).to_pandas()


def read_run(
    results_dir: str | Path,
    fallback_planning: dict[str, Any] | None = None,
    label: str = "",
) -> RunStats:
    """Line congestion (share of blocks with a non-zero capacity dual,
    ``Line/flow_cost``) and generation energy shares (``Generator/
    generation_sol`` x block duration) of one run."""
    d = Path(results_dir)
    pj = d / "planning.json"
    planning = (
        json.loads(pj.read_text(encoding="utf-8"))
        if pj.exists()
        else (fallback_planning or {})
    )
    stats = RunStats(label or d.name)
    lines = _names(planning, "line_array")
    fc, fs = d / "Line" / "flow_cost.parquet", d / "Line" / "flow_sol.parquet"
    if fc.exists() and fs.exists():
        cost = _table(fc, ["uid", "value"])
        total = _table(fs, ["uid"]).groupby("uid").size()
        nz = cost[cost["value"].abs() > DUAL_EPS].groupby("uid").size()
        for uid, n in nz.items():
            stats.congestion[lines.get(int(uid), str(uid))] = round(
                float(n) / max(float(total.get(uid, 1)), 1.0), 4
            )
    gs = d / "Generator" / "generation_sol.parquet"
    if gs.exists():
        gen = _table(gs, ["block", "uid", "value"])
        dur = _durations(planning)
        gen["e"] = gen["value"] * gen["block"].map(lambda b: dur.get(int(b), 1.0))
        by = gen.groupby("uid")["e"].sum()
        tot = float(by.clip(lower=0).sum()) or 1.0
        names = _names(planning, "generator_array")
        for uid, e in by.items():
            stats.energy[names.get(int(uid), str(uid))] = float(e) / tot
    return stats


def merge_congestion(runs: list[RunStats]) -> dict[str, tuple[float, str]]:
    """Line -> (largest share, ``label=share`` of every run)."""
    acc: dict[str, list[tuple[float, str]]] = defaultdict(list)
    for r in runs:
        for name, share in r.congestion.items():
            acc[name].append((share, r.label))
    return {
        k: (max(s for s, _ in v), "; ".join(f"{lab}={s:.3f}" for s, lab in v))
        for k, v in acc.items()
    }


def merge_energy(runs: list[RunStats]) -> dict[str, float]:
    """Generator -> energy share of the first run that has it."""
    out: dict[str, float] = {}
    for r in runs:
        for k, v in r.energy.items():
            out.setdefault(k, v)
    return out
