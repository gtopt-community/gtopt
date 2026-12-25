# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Opt-in (costly) lower-bound validation of a cut file.

A Benders cut ``alpha >= rhs + coef . x`` is valid when it never exceeds the
true cost-to-go ``Q(x)``.  ``Q`` is evaluated by solving a TAIL case with
gtopt: the system whose future cost the cuts approximate, started at the
sampled storage state ``x`` (each matched reservoir's ``eini``).  The
sampled states are the reservoir bounds' midpoint plus uniform draws in
``[emin, emax]`` (seeded).  Every cut is checked against every sample:
``rhs + coef . x <= Q(x) + tol * max(1, |Q(x)|)``.

Cuts of scene ``s`` are compared with the tail run's scene-``s`` objective
when the run reports one, else with the total objective.  This is a
sampling check (it can miss an invalid region, never flags a valid cut up
to the tolerance); it is never run by default.
"""

from __future__ import annotations

import copy
import csv
import io
import json
import random
import subprocess
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning

from .canonical import CutTable, parse_state_header

DEFAULT_TOL = 1e-6


@dataclass
class ValidationResult:
    """Outcome of :func:`validate_cuts`."""

    samples: int = 0
    violations: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """No cut exceeded the cost-to-go at any sample."""
        return not self.violations


def _objectives(output_dir: Path) -> tuple[float, dict[int, float]]:
    text = (output_dir / "solution.csv").read_text(encoding="utf-8")
    rows = list(csv.DictReader(io.StringIO(text)))
    total = 0.0
    per_scene: dict[int, float] = {}
    for row in rows:
        value = float(row["obj_value"])
        total += value
        if row.get("scene") not in (None, ""):
            uid = int(float(row["scene"]))
            per_scene[uid] = per_scene.get(uid, 0.0) + value
    return total, per_scene


def _reservoirs(case: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {
        str(r.get("name")): r for r in case.get("system", {}).get("reservoir_array", [])
    }


def _bound(value: Any, default: float) -> float:
    return float(value) if isinstance(value, (int, float)) else default


# pylint: disable-next=too-many-arguments,too-many-locals
def validate_cuts(
    table: CutTable,
    tail_case: Path,
    gtopt_bin: str,
    *,
    samples: int = 3,
    seed: int = 705,
    tol: float = DEFAULT_TOL,
    extra_args: list[str] | None = None,
) -> ValidationResult:
    """Solve the tail case at sampled states and check every cut."""
    case = load_case_planning(tail_case)
    rsv = _reservoirs(case)
    cols: list[tuple[int, str]] = []
    for i, h in enumerate(table.states):
        key = parse_state_header(h)
        if key.name in rsv and key.cls in ("", "Reservoir"):
            cols.append((i, key.name))
    rng = random.Random(seed)  # noqa: S311 -- reproducible sampling, not crypto
    states: list[dict[str, float]] = []
    lo = {n: _bound(rsv[n].get("emin"), 0.0) for _, n in cols}
    hi = {
        n: _bound(rsv[n].get("emax"), _bound(rsv[n].get("capacity"), lo[n]))
        for _, n in cols
    }
    states.append({n: 0.5 * (lo[n] + hi[n]) for _, n in cols})
    for _ in range(max(0, samples - 1)):
        states.append({n: rng.uniform(lo[n], hi[n]) for _, n in cols})
    result = ValidationResult()
    for k, x in enumerate(states):
        doc = copy.deepcopy(case)
        for r in doc.get("system", {}).get("reservoir_array", []):
            if r.get("name") in x:
                r["eini"] = x[r["name"]]
        with tempfile.TemporaryDirectory(prefix="gtopt-cuts-validate-") as tmp:
            tmpdir = Path(tmp)
            case_dir = tail_case.parent.resolve()
            doc.setdefault("options", {})
            doc["options"].setdefault("input_directory", str(case_dir))
            doc["options"]["output_directory"] = str(tmpdir / "out")
            doc["options"]["output_format"] = "csv"
            path = tmpdir / "tail.json"
            path.write_text(json.dumps(doc), encoding="utf-8")
            subprocess.run(  # noqa: S603 -- the caller-chosen gtopt binary
                [gtopt_bin, str(path), *(extra_args or [])],
                check=True,
                capture_output=True,
                cwd=case_dir,
            )
            total, per_scene = _objectives(tmpdir / "out")
        result.samples += 1
        for j, row in enumerate(table.rows):
            lb = row.rhs + sum(row.coeffs[i] * x[n] for i, n in cols)
            q = per_scene.get(row.scene, total) if row.scene is not None else total
            if lb > q + tol * max(1.0, abs(q)):
                result.violations.append(
                    f"cut #{j} (scene {row.scene}, iteration {row.iteration}) "
                    f"= {lb:.6g} exceeds the cost-to-go {q:.6g} at sample {k}"
                )
    return result
