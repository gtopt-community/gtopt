# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_shared.testing.roundtrip`` with a fake ``gtopt`` (no solver).

The fake records its argv and writes ``solver_status.json`` and / or
``solution.csv`` as the scenario says, so the method choice, the
argument list and the cost extraction are checked without a solve.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary, run_module, solve_cost
from gtopt_shared import gtopt_binary as gtopt_binary_mod

_FAKE = r"""
import json, os, sys
from pathlib import Path
args = sys.argv[1:]
out = Path(args[args.index("-d") + 1])
out.mkdir(parents=True, exist_ok=True)
(out / "argv.json").write_text(json.dumps(args))
mode = os.environ.get("FAKE_MODE", "csv")
if mode == "fail":
    sys.stderr.write("boom: infeasible\n")
    sys.exit(4)
if mode in ("sddp", "sddp_no_ub", "mono_status"):
    status = {"method": "monolithic" if mode == "mono_status" else "sddp"}
    if mode == "sddp":
        status["upper_bound"] = 1234.5
    (out / "solver_status.json").write_text(json.dumps(status))
if mode != "sddp":
    (out / "solution.csv").write_text(
        "scene,phase,status,obj_value\n1,1,0,10.25\n1,2,0,5.5\n"
    )
"""


@pytest.fixture(name="fake_gtopt")
def fake_gtopt_launcher(tmp_path: Path) -> str:
    script = tmp_path / "fake_gtopt.py"
    script.write_text(_FAKE, encoding="utf-8")
    launcher = tmp_path / "gtopt"
    launcher.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n')
    launcher.chmod(0o755)
    return str(launcher)


def _case(tmp_path: Path, options: dict | None) -> Path:
    case = tmp_path / "case" / "planning.json"
    case.parent.mkdir(parents=True, exist_ok=True)
    doc: dict = {"system": {}}
    if options is not None:
        doc["options"] = options
    case.write_text(json.dumps(doc), encoding="utf-8")
    return case


def _argv(out: Path) -> list[str]:
    return json.loads((out / "argv.json").read_text(encoding="utf-8"))


@pytest.mark.parametrize(
    ("options", "expected"),
    [
        (None, "monolithic"),
        ({}, "monolithic"),
        ({"method": None}, "monolithic"),
        ({"method": "cascade"}, "sddp"),
        ({"method": "sddp"}, "sddp"),
    ],
)
def test_method_from_the_case(
    tmp_path: Path, fake_gtopt: str, options: dict | None, expected: str
) -> None:
    case = _case(tmp_path, options)
    out = tmp_path / "out"
    assert solve_cost(fake_gtopt, case, out) == pytest.approx(15.75)
    argv = _argv(out)
    assert argv[0] == str(case)
    assert f"method={expected}" in argv
    assert f"input_directory={case.parent}" in argv
    assert argv[argv.index("--solver") + 1] == "highs"


def test_explicit_method_and_sets(
    tmp_path: Path, fake_gtopt: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("FAKE_MODE", "sddp")
    case = _case(tmp_path, {"method": "monolithic"})
    out = tmp_path / "deep" / "out"  # created by solve_cost
    cost = solve_cost(fake_gtopt, case, out, method="sddp", sets=("a=1", "b.c=2"))
    assert cost == 1234.5  # the SDDP upper bound, not the solution.csv sum
    argv = _argv(out)
    assert "method=sddp" in argv and "method=monolithic" not in argv
    assert argv[-4:] == ["--set", "a=1", "--set", "b.c=2"]


@pytest.mark.parametrize("mode", ["sddp_no_ub", "mono_status"])
def test_status_without_sddp_bound_uses_solution_csv(
    tmp_path: Path, fake_gtopt: str, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    monkeypatch.setenv("FAKE_MODE", mode)
    out = tmp_path / "out"
    assert solve_cost(fake_gtopt, _case(tmp_path, None), out) == pytest.approx(15.75)
    assert (out / "solver_status.json").is_file()


def test_solver_failure_raises(
    tmp_path: Path, fake_gtopt: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("FAKE_MODE", "fail")
    with pytest.raises(RuntimeError, match=r"gtopt failed \(4\): boom: infeasible"):
        solve_cost(fake_gtopt, _case(tmp_path, None), tmp_path / "out")


def test_gtopt_binary_lookup(
    tmp_path: Path, fake_gtopt: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("GTOPT_BIN", fake_gtopt)
    assert gtopt_binary() == fake_gtopt
    # Closed by default (#798): no build tree, no install, and a gtopt on
    # PATH is not used ...
    monkeypatch.setattr(gtopt_binary_mod, "_standard_build_paths", list)
    monkeypatch.setattr(gtopt_binary_mod, "interpreter_bin_dirs", list)
    monkeypatch.setattr(gtopt_binary_mod, "marker_bin_dir", lambda: None)
    monkeypatch.setenv("GTOPT_BIN", str(tmp_path / "missing"))
    monkeypatch.setenv("PATH", str(Path(fake_gtopt).parent))
    monkeypatch.delenv(gtopt_binary_mod.ALLOW_PATH_ENV, raising=False)
    assert gtopt_binary() is None
    # ... unless GTOPT_ALLOW_PATH_TOOLS=1 opens it.
    monkeypatch.setenv(gtopt_binary_mod.ALLOW_PATH_ENV, "1")
    assert gtopt_binary() == fake_gtopt
    monkeypatch.delenv("GTOPT_BIN")
    monkeypatch.setenv("PATH", str(tmp_path / "empty"))
    assert gtopt_binary() is None


@pytest.mark.parametrize("pythonpath", [None, "/some/extra/dir"])
def test_run_module_puts_scripts_first_on_pythonpath(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, pythonpath: str | None
) -> None:
    if pythonpath is None:
        monkeypatch.delenv("PYTHONPATH", raising=False)
    else:
        monkeypatch.setenv("PYTHONPATH", pythonpath)
    mod = tmp_path / "probe_mod_rt.py"
    mod.write_text(
        "import os, sys\nprint(os.environ['PYTHONPATH'])\nprint(sys.argv[1:])\n",
        encoding="utf-8",
    )
    proc = run_module("probe_mod_rt", "x", Path("y"), cwd=tmp_path)
    assert proc.returncode == 0, proc.stderr
    path_line, argv_line = proc.stdout.splitlines()
    scripts = str(Path(__file__).resolve().parents[2])
    parts = path_line.split(":")
    assert parts[0] == scripts
    assert parts[1:] == ([] if pythonpath is None else [pythonpath])
    assert argv_line == "['x', 'y']"
