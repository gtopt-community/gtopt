# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: run_gtopt checks every cascade level of a real gtopt run.

The classic 3-bus loop (Kirschen & Strbac, *Fundamentals of Power System
Economics*, ch. 6): cheap unit at b1 (10 $/MWh), expensive unit and the
300 MW load at b3 (100 $/MWh), b2-b3 limited to 50 MW, equal reactances.
Under Kirchhoff the empty bus b2 prices at ``100 - (2/3)·270 = -80``
$/MWh (KVL angular coupling).  Two phases (one block each) and a
2-level cascade whose levels both keep Kirchhoff, so the negative LMP
must be flagged at BOTH levels: the intermediate level from its own dir
(``<out>/<level>/``, made by the ``write_level_outputs`` run_gtopt adds)
and the last level from ``<out>``.  ``--output-checks off`` writes no
report and adds no gtopt argument.

Runs the compiled gtopt (``GTOPT_BIN``, else the in-tree build); skipped
without one.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

import pytest


def _gtopt_binary() -> Path | None:
    env = os.environ.get("GTOPT_BIN")
    if env and Path(env).is_file() and os.access(env, os.X_OK):
        return Path(env)
    candidate = Path(__file__).resolve().parents[3] / "build" / "standalone" / "gtopt"
    if candidate.is_file() and os.access(candidate, os.X_OK):
        return candidate
    return None


def _line(uid: int, a: str, b: str, tmax: float) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": f"l{a[1:]}_{b[1:]}",
        "bus_a": a,
        "bus_b": b,
        "reactance": 0.1,
        "tmax_ab": tmax,
        "tmax_ba": tmax,
    }


def _case() -> dict[str, Any]:
    kvl = {"use_single_bus": False, "use_kirchhoff": True}
    return {
        "options": {
            "output_format": "parquet",
            "method": "cascade",
            "model_options": {
                **kvl,
                "demand_fail_cost": 1000.0,
                "scale_objective": 1.0,
            },
            "cascade_options": {
                "level_array": [
                    {"uid": 1, "name": "first", "model_options": kvl},
                    {
                        "uid": 2,
                        "name": "second",
                        "model_options": kvl,
                        "transition": {"inherit_optimality_cuts": -1},
                    },
                ]
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 1.0}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1},
                {"uid": 2, "first_block": 1, "count_block": 1},
            ],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 1},
                {"uid": 2, "first_stage": 1, "count_stage": 1},
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "loop3",
            "bus_array": [
                {"uid": 1, "name": "b1"},
                {"uid": 2, "name": "b2"},
                {"uid": 3, "name": "b3"},
            ],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0, "pmax": 1000.0},
                {"uid": 3, "name": "g3", "bus": "b3", "gcost": 100.0, "pmax": 1000.0},
            ],
            "demand_array": [{"uid": 1, "name": "d3", "bus": "b3", "lmax": 300.0}],
            "line_array": [
                _line(1, "b1", "b2", 1000.0),
                _line(2, "b2", "b3", 50.0),
                _line(3, "b1", "b3", 1000.0),
            ],
        },
    }


def _run(tmp_path: Path, mode: str) -> tuple[subprocess.CompletedProcess, Path]:
    binary = _gtopt_binary()
    assert binary is not None
    case = tmp_path / "loop3"
    case.mkdir()
    (case / "loop3.json").write_text(json.dumps(_case()), encoding="utf-8")
    env = {
        **os.environ,
        "GTOPT_BIN": str(binary),
        "GTOPT_SOLVER": os.environ.get("GTOPT_SOLVER") or "highs",
    }
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "run_gtopt",
            str(case),
            "--no-check",
            "--ui",
            "plain",
            "--output-checks",
            mode,
        ],
        cwd=Path(__file__).resolve().parents[2],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    # run_gtopt passes gtopt a sanitized planning JSON: output "output".
    return proc, case / "output"


pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        _gtopt_binary() is None,
        reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
    ),
]


def test_cascade_negative_lmp_flagged_at_every_level(tmp_path: Path) -> None:
    proc, out = _run(tmp_path, "cheap")
    assert proc.returncode == 0, proc.stdout[-4000:] + proc.stderr[-4000:]
    summary = json.loads((out / "checks" / "summary.json").read_text("utf-8"))
    levels = {e["name"]: e for e in summary["levels"]}
    assert set(levels) == {"first", "second"}
    assert levels["first"]["dir"].endswith("first") and not levels["first"]["final"]
    assert levels["second"]["final"]
    for entry in levels.values():
        neg = entry["negative_duals"]
        assert neg["status"] == "WARN"
        assert neg["neg_cells"] == 2  # b2 in both blocks
        assert neg["min"] == pytest.approx(-80.0, abs=1e-3)
        assert "level_bounds" in entry
    report = json.loads((out / "checks" / "first.json").read_text("utf-8"))
    assert report["negative_duals"]["attribution"]["classes"]["A"]["cells"] == 2
    text = proc.stdout + proc.stderr
    # The watcher flagged the first level while gtopt was running.
    assert "run_gtopt: output checks [first]" in text
    assert "output checks per level:" in text
    assert "[first]" in text and "[second]" in text


def test_cascade_output_checks_off(tmp_path: Path) -> None:
    proc, out = _run(tmp_path, "off")
    assert proc.returncode == 0, proc.stdout[-4000:] + proc.stderr[-4000:]
    assert not (out / "checks").exists()
    assert not (out / "check_output_summary.json").exists()
    # No write_level_outputs was added: no level dir.
    assert not (out / "first" / "level_summary.json").exists()
