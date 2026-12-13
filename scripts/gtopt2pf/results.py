# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operating point of one block from a gtopt output directory.

Reads, for one (scenario, stage, block), the solution streams

* ``Generator/generation_sol`` -> generator set-points [MW],
* ``Demand/load_sol`` -> served load [MW],
* ``Line/flow_sol`` (else ``flowp_sol - flown_sol``) -> DC-link flows [MW],

through :func:`gtopt_shared.output_reader.open_results`, which knows
every on-disk layout gtopt writes (CSV / Parquet, per-scene / per-phase
shards, compressed).
"""

from __future__ import annotations

import logging
from pathlib import Path

from gtopt_shared.output_reader import OutputDir, open_results

from gtopt2pf.network import OperatingPoint

logger = logging.getLogger(__name__)


def _values(res: OutputDir, stem: str, keys: dict[str, int]) -> dict[int, float]:
    """``uid -> value`` of stream ``stem`` at ``keys`` (empty if absent)."""
    frame = res.read_pandas(stem, **keys)
    if frame is None or frame.empty or "uid" not in frame.columns:
        return {}
    return {int(u): float(v) for u, v in zip(frame["uid"], frame["value"], strict=True)}


def read_operating_point(
    output_dir: str | Path, scenario: int, stage: int, block: int
) -> OperatingPoint:
    """Dispatch of block ``(scenario, stage, block)`` (UIDs) of a solution.

    Raises
    ------
    FileNotFoundError
        If ``output_dir`` is not a directory.
    ValueError
        If the directory has no generation for that block.
    """
    path = Path(output_dir)
    if not path.is_dir():
        raise FileNotFoundError(f"gtopt output directory not found: {path}")
    res = open_results(path)
    keys = {"scenario": scenario, "stage": stage, "block": block}
    generation = _values(res, "Generator/generation_sol", keys)
    if not generation:
        raise ValueError(
            f"{path}: no Generator/generation_sol rows for scenario {scenario}, "
            f"stage {stage}, block {block}"
        )
    flow = _values(res, "Line/flow_sol", keys)
    if not flow:
        pos = _values(res, "Line/flowp_sol", keys)
        neg = _values(res, "Line/flown_sol", keys)
        flow = {u: pos.get(u, 0.0) - neg.get(u, 0.0) for u in set(pos) | set(neg)}
    point = OperatingPoint(
        generation=generation,
        load=_values(res, "Demand/load_sol", keys),
        line_flow=flow,
        label=f"gtopt solution {path.name}: scenario {scenario}, stage {stage}, "
        f"block {block}",
    )
    logger.info(
        "operating point: %d generators, %d demands, %d line flows (%s)",
        len(point.generation),
        len(point.load),
        len(point.line_flow),
        point.label,
    )
    return point
