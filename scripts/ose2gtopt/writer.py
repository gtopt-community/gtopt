# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a converted case: ``<name>.json``, ``<Class>/<field>.parquet``, report."""

from __future__ import annotations

import copy
import json
import logging
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.json_planning import write_planning
from ose2gtopt.builder import CaseBuild, Schedules

__all__ = ["line_loss_flags", "write_case", "write_schedules"]

logger = logging.getLogger(__name__)

_INT_COLS = ("scenario", "stage", "block", "uid")


def line_loss_flags(planning: dict[str, Any]) -> int:
    """Write ``use_line_losses`` per line only where it differs from the global.

    The builder and the reductions mark every lossy line with
    ``use_line_losses: True``.  A per-line ``true`` would override the global
    option in gtopt (``--set model_options.line_losses_mode=none`` or
    ``use_line_losses=false`` would leave the losses on), so the marker is
    dropped where it equals ``model_options.use_line_losses`` (gtopt default
    ``true``).  A line with resistance but no losses gets an explicit
    ``false`` when the global is ``true``, unless its own
    ``line_losses_mode`` decides (the unlimited lines' ``none``).  Returns
    the number of explicit per-line flags left.
    """
    model = planning.get("options", {}).get("model_options", {})
    glob = bool(model.get("use_line_losses", True))
    explicit = 0
    for line in planning.get("system", {}).get("line_array", []):
        lossy = bool(line.pop("use_line_losses", False))
        if line.get("line_losses_mode") is not None:
            continue  # the per-line mode decides (unlimited lines: none)
        if lossy == glob or (not lossy and not line.get("resistance")):
            continue
        line["use_line_losses"] = lossy
        explicit += 1
    return explicit


def write_schedules(schedules: Schedules, out_dir: str | Path) -> None:
    """``<out>/<Class>/<stem>.parquet`` for every schedule table."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    for (cls, fld), cols in schedules.cols.items():
        arrays = {
            col: pa.array(vals, type=pa.int32() if col in _INT_COLS else pa.float64())
            for col, vals in cols.items()
        }
        table = pa.table(arrays)
        path = out / cls / f"{fld}.parquet"
        path.parent.mkdir(parents=True, exist_ok=True)
        pq.write_table(table, path, compression="zstd")


def write_case(build: CaseBuild, out_dir: str | Path, name: str) -> Path:
    """Write the planning, its schedules and ``ose2gtopt_report.json``.

    ``build`` is left as it was, so the case can be written again
    (``--flowgates iterate`` writes it once per round).
    """
    out = Path(out_dir)
    planning = copy.deepcopy(build.planning)
    line_loss_flags(planning)
    write_schedules(build.schedules, out)
    report = {
        "summary": build.summary,
        "issues": build.issues,
    }
    (out / "ose2gtopt_report.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    json_path = write_planning(planning, out / f"{name}.json")
    logger.info(
        "wrote %s: %s (%d issues)",
        json_path,
        ", ".join(f"{k}={v}" for k, v in sorted(build.summary.items())),
        len(build.issues),
    )
    return json_path
