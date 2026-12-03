# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI and workflow tests with a fake gtopt (a small Python script)."""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

from gtopt_unit_study.main import main
from gtopt_unit_study.report import _fmt, md_table, write_charts
from gtopt_unit_study.workflow import RunConfig, gtopt_command, policy_comparison

FAKE = r"""
import csv, json, os, sys
from pathlib import Path
args = sys.argv[1:]
case = Path(args[0]); out = Path(args[args.index("-d") + 1])
out.mkdir(parents=True, exist_ok=True)
(out / "argv.json").write_text(json.dumps(args))
if os.environ.get("FAKE_GTOPT_FAIL") and "hot" in str(out):
    sys.exit(3)
plan = json.loads(case.read_text(encoding="utf-8"))
sysd = plan["system"]
for k, bat in enumerate(sysd.get("battery_array", [])):
    sysd["generator_array"].append({"uid": 1000 + k, "name": bat["name"] + "_gen",
                                    "bus": bat["bus"]})
    sysd.setdefault("demand_array", []).append(
        {"uid": 2000 + k, "name": bat["name"] + "_dem", "bus": bat["bus"]})
(out / "planning.json").write_text(json.dumps(plan))
blocks = plan["simulation"]["block_array"]; stages = plan["simulation"]["stage_array"]
scen = [s["uid"] for s in plan["simulation"]["scenario_array"]]
def stage_of(b):
    for st in stages:
        if st["first_block"] <= b < st["first_block"] + st["count_block"]:
            return st["uid"]
def write(cls, field, rows):
    d = out / cls; d.mkdir(exist_ok=True)
    with open(d / (field + ".csv"), "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(["scenario", "stage", "block", "uid", "value"])
        w.writerows(rows)
gen, lmp, load = [], [], []
for s in scen:
    for b, blk in enumerate(blocks):
        for g in sysd["generator_array"]:
            v = 0.3 * float(g.get("capacity", 10) or 10) if b % 2 else 0.0
            gen.append([s, stage_of(b), blk["uid"], g["uid"], v])
        for bus in sysd["bus_array"]:
            lmp.append([s, stage_of(b), blk["uid"], bus["uid"], 40.0 + 10 * (b % 2) + s])
        for d in sysd.get("demand_array", []):
            if d["name"].endswith("_dem"):
                load.append([s, stage_of(b), blk["uid"], d["uid"], 0.0 if b % 2 else 2.0])
write("Generator", "generation_sol", gen); write("Bus", "balance_dual", lmp)
write("Demand", "load_sol", load)
hot = "--recover" in args
hist = [{"lower_bound": 120.0 if hot else 90.0, "upper_bound": 100.0, "gap": -0.2 if hot else 0.1,
         "iteration_s": 0.1}]
(out / "solver_status.json").write_text(json.dumps(
    {"status": "converged", "elapsed_s": 0.2, "history": hist}))
(out / "cuts").mkdir(exist_ok=True); (out / "cuts" / "sddp_cuts.parquet").write_bytes(b"x")
"""


@pytest.fixture
def fake_gtopt(tmp_path: Path) -> str:
    script = tmp_path / "fake_gtopt.py"
    script.write_text(FAKE, encoding="utf-8")
    launcher = tmp_path / "gtopt"
    launcher.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n')
    launcher.chmod(0o755)
    return str(launcher)


def test_derive_cli(base_case: Path, tmp_path: Path, capsys) -> None:
    rc = main(
        ["derive", str(base_case), "-o", str(tmp_path / "d"), "--kind", "solar",
         "--bus", "2", "--capacity", "30", "-v"]
    )  # fmt: skip
    assert rc == 0 and "NEW_SOLAR_2_30MW" in capsys.readouterr().out
    cand = tmp_path / "c.csv"
    cand.write_text("bus,power_mw\nb1,10\nb2,20\n", encoding="utf-8")
    rc = main(
        ["derive", str(base_case), "-o", str(tmp_path / "many"),
         "--candidates", str(cand), "--duration-h", "4", "--kind", "bess"]
    )  # fmt: skip
    assert rc == 0
    assert (tmp_path / "many" / "NEW_BESS_b2_20MW" / "case.json").is_file()
    assert main(["derive", str(base_case), "-o", str(tmp_path / "x")]) == 2


def test_run_cli(base_case: Path, tmp_path: Path, fake_gtopt: str) -> None:
    w = tmp_path / "w"
    rc = main(
        ["run", str(base_case), "-w", str(w), "--gtopt", fake_gtopt,
         "--solver", "highs", "--set", "sddp_options.max_iterations=3",
         "--gtopt-arg=--lp-only", "--hot", "--kind", "bess", "--bus", "b2",
         "--capacity", "10", "--energy", "40", "--capex", "100",
         "--energy-capex", "10", "--fixed-om", "1", "--life", "10"]
    )  # fmt: skip
    assert rc == 0
    unit = w / "NEW_BESS_b2_10MW"
    md = (unit / "report" / "unit_study.md").read_text(encoding="utf-8")
    assert "SDDP convergence" in md and "negative gap" in md
    assert "The unit under each run's policy" in md
    assert (unit / "report" / "unit_study.xlsx").is_file()
    hot = json.loads((unit / "hot" / "argv.json").read_text(encoding="utf-8"))
    assert "--recover" in hot and "sddp_options.recovery_mode=cuts" in hot
    assert "sddp_options.cut_recovery_mode=keep" in hot
    assert "--lp-only" in hot and "sddp_options.max_iterations=3" in hot
    cuts = [a for a in hot if a.startswith("sddp_options.cuts_input_file=")]
    assert cuts and cuts[0].endswith("base/out/cuts/sddp_cuts.parquet")

    # stats subcommand on the hot run, with economics overrides
    rc = main(
        ["stats", str(unit / "case" / "case.json"), str(unit / "hot"),
         "--unit", "NEW_BESS_b2_10MW", "--base-results", str(w / "base" / "out"),
         "-o", str(tmp_path / "rep"), "--capex", "5"]
    )  # fmt: skip
    assert rc == 0 and (tmp_path / "rep" / "unit_study.md").is_file()


def test_run_cli_variants(base_case: Path, tmp_path: Path, fake_gtopt: str) -> None:
    w = tmp_path / "w"
    assert main(["run", str(base_case), "-w", str(w), "--gtopt", fake_gtopt,
                 "--kind", "thermal", "--bus", "1", "--capacity", "5"]) == 0  # fmt: skip
    # reuse the solved base, cold only, stats from cold, dry run
    base_out = w / "base" / "out"
    assert main(["run", str(base_case), "-w", str(w), "--base-results",
                 str(base_out), "--gtopt", fake_gtopt, "--kind",
                 "thermal", "--bus", "1", "--capacity", "6"]) == 0  # fmt: skip
    md = (w / "NEW_THERMAL_1_6MW" / "report" / "unit_study.md").read_text(
        encoding="utf-8"
    )
    assert "Statistics from the run in cold" in md
    assert main(["run", str(base_case), "-w", str(tmp_path / "dry"), "--dry-run",
                 "--base-results", str(base_out), "--gtopt", fake_gtopt,
                 "--kind", "thermal", "--bus", "1", "--capacity", "7"]) == 0  # fmt: skip
    assert not (tmp_path / "dry" / "NEW_THERMAL_1_7MW" / "hot" / "argv.json").exists()


def test_run_cli_failures(
    base_case: Path, tmp_path: Path, fake_gtopt: str, monkeypatch, capsys
) -> None:
    w = tmp_path / "w"
    monkeypatch.setenv("FAKE_GTOPT_FAIL", "1")
    rc = main(["run", str(base_case), "-w", str(w), "--gtopt", fake_gtopt,
               "--hot", "--kind", "thermal", "--bus", "1", "--capacity", "5"])  # fmt: skip
    assert rc == 2 and "gtopt exited 3" in capsys.readouterr().err
    empty = tmp_path / "empty_base"
    empty.mkdir()
    rc = main(["run", str(base_case), "-w", str(w), "--base-results", str(empty),
               "--gtopt", fake_gtopt, "--hot", "--no-cold", "--kind", "thermal",
               "--bus", "1", "--capacity", "8"])  # fmt: skip
    assert rc == 2 and "base cuts not found" in capsys.readouterr().err
    rc = main(["run", str(base_case), "-w", str(w), "--base-results", str(empty),
               "--gtopt", fake_gtopt, "--no-cold", "--kind", "thermal",
               "--bus", "1", "--capacity", "9"])  # fmt: skip
    assert rc == 2 and "the hot run, but that run is off" in capsys.readouterr().err


def test_gtopt_command_and_helpers(tmp_path: Path) -> None:
    cmd = gtopt_command(RunConfig(), tmp_path / "c.json", tmp_path / "o")
    assert cmd[:2] == ["gtopt", str(tmp_path / "c.json")] and "--recover" not in cmd
    assert _fmt(None) == "" and _fmt(True) == "True" and _fmt(3) == "3"
    assert _fmt(float("nan")) == "" and _fmt(2.0) == "2" and _fmt(1.5e7) == "1.500e+07"
    assert _fmt(0.5) == "0.500" and _fmt(1234.5) == "1,234" and _fmt("a") == "a"
    import pandas as pd  # pylint: disable=import-outside-toplevel

    assert md_table(pd.DataFrame({"a": [1]}), ["a", "zz"]).startswith("| a |")


def test_policy_comparison_zero_base() -> None:
    import pandas as pd  # pylint: disable=import-outside-toplevel

    class _S:  # minimal UnitStats stand-in
        def __init__(self, rev: float) -> None:
            self.total = pd.DataFrame(
                [{"statistic": "mean", "revenue": rev, "capture_price": rev,
                  "generation_gwh": rev}]
            )  # fmt: skip

    out = policy_comparison({"hot": _S(2.0), "cold": _S(0.0)})  # type: ignore[dict-item]
    assert out["run"].tolist() == ["hot", "cold"]


def test_charts_without_matplotlib(monkeypatch, tmp_path: Path) -> None:
    import builtins  # pylint: disable=import-outside-toplevel

    real = builtins.__import__

    def fake(name, *a, **k):
        if name.startswith("matplotlib"):
            raise ImportError(name)
        return real(name, *a, **k)

    monkeypatch.setattr(builtins, "__import__", fake)
    assert not write_charts(None, tmp_path)  # type: ignore[arg-type]


def test_module_entry_point(monkeypatch, capsys) -> None:
    import runpy  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(sys, "argv", ["gtopt_unit_study", "--help"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_unit_study", run_name="__main__")
    assert exc.value.code == 0 and "derive" in capsys.readouterr().out
