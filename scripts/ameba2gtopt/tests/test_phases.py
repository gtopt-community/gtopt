# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--phases year``: one SDDP phase per modeled year."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

import pytest

from ameba2gtopt.convert import (
    SDDP_CONVERGENCE_TOL,
    SDDP_MAX_ITERATIONS,
    ConvertOptions,
    ConvertResult,
    _Builder,
    convert,
)
from ameba2gtopt.main import main
from ameba2gtopt.reader import read_package


def _run(package_dir: Path, **kw: Any) -> ConvertResult:
    return convert(
        read_package(package_dir),
        ConvertOptions(name="tiny", months=[1, 4, 7, 10], hours_per_block=6, **kw),
    )


def test_default_stays_monolithic(package_dir: Path) -> None:
    planning = _run(package_dir).planning
    assert planning["options"]["method"] == "monolithic"
    assert "sddp_options" not in planning["options"]
    assert "phase_array" not in planning["simulation"]


def test_one_phase_per_year(package_dir: Path) -> None:
    mono = _run(package_dir).planning
    phased = _run(package_dir, phases="year").planning
    sim = phased["simulation"]
    stages = sim["stage_array"]
    assert sim["phase_array"] == [
        {"uid": 1, "name": "2020", "first_stage": 0, "count_stage": 4},
        {"uid": 2, "name": "2025", "first_stage": 4, "count_stage": 4},
    ]
    # every stage in exactly one phase, in order, of that phase's year
    covered = []
    for phase in sim["phase_array"]:
        first, count = phase["first_stage"], phase["count_stage"]
        covered.extend(range(first, first + count))
        assert {s["name"][:4] for s in stages[first : first + count]} == {phase["name"]}
    assert covered == list(range(len(stages)))
    opts = phased["options"]
    assert opts["method"] == "sddp"
    assert opts["sddp_options"] == {
        "max_iterations": SDDP_MAX_ITERATIONS,
        "convergence_tol": SDDP_CONVERGENCE_TOL,
    }
    # nothing else changes: same stages, blocks and system
    assert stages == mono["simulation"]["stage_array"]
    assert sim["block_array"] == mono["simulation"]["block_array"]
    assert phased["system"] == mono["system"]
    assert opts["model_options"] == mono["options"]["model_options"]


def test_no_row_crosses_a_phase(package_dir: Path) -> None:
    """Every stage-restricted user constraint names stages of one year."""
    planning = _run(package_dir, phases="year").planning
    year_of = {
        i + 1: s["name"][:4]
        for i, s in enumerate(planning["simulation"]["stage_array"])
    }
    rows = planning["system"].get("user_constraint_array", [])
    assert rows
    for row in rows:
        match = re.search(r"for\(stage in \{([^}]*)\}\)", row["expression"])
        if match is None:
            assert "stage" not in row["expression"]
            continue
        uids = [int(v) for v in match.group(1).split(",")]
        assert len({year_of[u] for u in uids}) == 1, row["name"]


def test_non_consecutive_years_refused(package_dir: Path) -> None:
    builder = _Builder(
        read_package(package_dir),
        ConvertOptions(name="tiny", months=[1, 7], hours_per_block=24, phases="year"),
    )
    a, b, c, d = builder.grid.stages
    builder.grid = _Grid((a, c, b, d))  # type: ignore[assignment]
    with pytest.raises(ValueError, match="not consecutive"):
        builder.year_phases()


class _Grid:  # pylint: disable=too-few-public-methods
    def __init__(self, stages: tuple[Any, ...]) -> None:
        self.stages = stages


def test_cli_phases(package_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "case"
    argv = [
        "convert",
        str(package_dir),
        "-o",
        str(out),
        "--name",
        "tiny",
        "--months",
        "1,7",
        "--hours-per-block",
        "12",
        "--phases",
        "year",
        "--sddp-max-iterations",
        "50",
        "--sddp-convergence-tol",
        "0.01",
    ]
    assert main(argv) == 0
    planning = json.loads((out / "tiny.json").read_text(encoding="utf-8"))
    assert planning["options"]["method"] == "sddp"
    assert planning["options"]["sddp_options"] == {
        "max_iterations": 50,
        "convergence_tol": 0.01,
    }
    assert [p["count_stage"] for p in planning["simulation"]["phase_array"]] == [2, 2]
