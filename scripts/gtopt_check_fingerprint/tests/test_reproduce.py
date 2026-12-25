# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_check_fingerprint reproduce``: inputs, options, LP hashes, results."""

from __future__ import annotations

import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_fingerprint._cli import main
from gtopt_check_fingerprint._reproduce import reproduce, strip_locations
from gtopt_shared.gtopt_binary import find_gtopt_binary


def _run_dir(
    root: Path,
    name: str,
    *,
    obj: float = 100.0,
    flat: str = "f" * 64,
    table_sha: str = "a" * 64,
    options: dict[str, Any] | None = None,
    bounds: tuple[float, float] | None = None,
) -> Path:
    out = root / name
    out.mkdir()
    manifest = {
        "format": "gtopt-run-manifest",
        "version": 1,
        "manifest_id": name * 4,
        "gtopt": {"revision": "v1"},
        "solver": {"name": "highs", "version": "1.16.0"},
        "options": options
        if options is not None
        else {"output_directory": str(out), "lp_only": False},
        "inputs": [
            {
                "role": "input_table",
                "path": "case/lmax.parquet",
                "abs_path": "/case/lmax.parquet",
                "sha256": table_sha,
            }
        ],
        "process_inputs": [],
        "fingerprints": [
            {
                "scene_uid": 1,
                "phase_uid": 1,
                "hashes": {"level": 3, "structural": "s", "flat": flat},
            }
        ],
    }
    (out / "gtopt_manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    (out / "solution.csv").write_text(
        "scene,phase,status,status_name,obj_value,gap,gap_change,scale_objective\n"
        f"0,0,0,optimal,{obj!r},0,1,1000\n",
        encoding="utf-8",
    )
    if bounds is not None:
        (out / "solver_status.json").write_text(
            json.dumps({"lower_bound": bounds[0], "upper_bound": bounds[1]}),
            encoding="utf-8",
        )
    return out


def _bad(report) -> set[str]:
    return {c.what for c in report.checks if c.status == "differ"}


def test_strip_locations() -> None:
    tree = {
        "input_directory": "/case/input",
        "output_directory": "x",
        "sddp_options": {"cut_directory": "c", "max_iterations": 3},
        "level_array": [{"log_directory": "l", "k": 1}],
    }
    assert strip_locations(tree) == {
        "sddp_options": {"max_iterations": 3},
        "level_array": [{"k": 1}],
    }


def test_identical_runs_reproduce(tmp_path: Path) -> None:
    a = _run_dir(tmp_path, "a", bounds=(1.0, 2.0))
    b = _run_dir(tmp_path, "b", obj=100.0 * (1 + 1e-9), bounds=(1.0, 2.0))
    report = reproduce(a, b)
    assert report.ok, report.checks
    assert {"inputs", "options", "lp.flat", "objective"} <= {
        c.what for c in report.checks if c.status == "ok"
    }


def test_each_kind_of_difference(tmp_path: Path) -> None:
    a = _run_dir(tmp_path, "a", bounds=(1.0, 2.0))
    assert _bad(reproduce(a, _run_dir(tmp_path, "b1", obj=101.0))) == {"objective"}
    assert _bad(reproduce(a, _run_dir(tmp_path, "b2", flat="0" * 64))) == {"lp.flat"}
    assert _bad(reproduce(a, _run_dir(tmp_path, "b3", table_sha="b" * 64))) == {
        "input.input_table"
    }
    assert reproduce(
        a, _run_dir(tmp_path, "b4", table_sha="c" * 64), allow_input_changes=True
    ).ok
    assert _bad(reproduce(a, _run_dir(tmp_path, "b5", options={"lp_only": True}))) == {
        "options"
    }
    assert _bad(reproduce(a, _run_dir(tmp_path, "b6", bounds=(1.5, 2.0)))) == {
        "lower_bound"
    }
    # A looser tolerance accepts the objective drift.
    assert reproduce(a, _run_dir(tmp_path, "b7", obj=100.001), rtol=1e-3).ok


def test_missing_fingerprints_and_solution_are_skipped(tmp_path: Path) -> None:
    a = _run_dir(tmp_path, "a")
    b = _run_dir(tmp_path, "b")
    for d in (a, b):
        m = json.loads((d / "gtopt_manifest.json").read_text(encoding="utf-8"))
        m.pop("fingerprints")
        (d / "gtopt_manifest.json").write_text(json.dumps(m), encoding="utf-8")
        (d / "solution.csv").unlink()
    report = reproduce(a, b)
    assert report.ok
    assert {c.what for c in report.checks if c.status == "skipped"} == {
        "lp",
        "objective",
    }


def test_cli_reproduce(tmp_path: Path, capsys) -> None:
    a = _run_dir(tmp_path, "a")
    b = _run_dir(tmp_path, "b")
    assert main(["reproduce", "-v", str(a), str(b)]) == 0
    assert "REPRODUCED" in capsys.readouterr().out
    c = _run_dir(tmp_path, "c", obj=1.0)
    assert main(["reproduce", str(a), str(c)]) == 1
    out = capsys.readouterr().out
    assert "NOT REPRODUCED" in out
    assert "objective" in out
    assert main(["reproduce", str(a), str(tmp_path / "missing")]) == 2


_CASE = """{
  "options": {"output_compression": "uncompressed"},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "repro_case",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
}"""


@pytest.mark.skipif(find_gtopt_binary() is None, reason="gtopt binary not available")
def test_gtopt_deterministic_rerun_reproduces(tmp_path: Path) -> None:
    binary = find_gtopt_binary()
    assert binary is not None
    case = tmp_path / "repro.json"
    case.write_text(_CASE, encoding="utf-8")
    outs = []
    for name in ("a", "b"):
        out = tmp_path / f"out_{name}"
        proc = subprocess.run(
            [
                "bash",
                "-c",
                'ulimit -c unlimited; exec "$@"',
                "gtopt",
                binary,
                str(case),
                "--deterministic",
                "--set",
                f"output_directory={out}",
            ],
            cwd=tmp_path,
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]
        outs.append(out)
    report = reproduce(outs[0], outs[1])
    assert report.ok, report.checks
    assert any(c.what == "lp.flat" and c.status == "ok" for c in report.checks)
