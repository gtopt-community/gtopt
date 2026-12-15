# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI, report files and the topology wrapper."""

from __future__ import annotations

import csv
import json
import sys
import types

import pytest

from gtopt_check_system._report import classes, summary_md, suspects, write_csv
from gtopt_check_system.main import main
from gtopt_check_system.topology import run_topology, topology_summary


def _args(inputs, cmd, *extra):
    return [
        cmd, str(inputs["case"]), "--network", str(inputs["network"]),
        "--substations", str(inputs["substations"]),
        "--centrals", str(inputs["centrals"]), "--turbines", str(inputs["turbines"]),
        "--cne", str(inputs["cne"]), "--verified", str(inputs["verified"]),
        "--peer", str(inputs["peer"]), "--results", f"{inputs['results']}=r1",
        "-o", str(inputs["out"]), *extra,
    ]  # fmt: skip


def _read(path):
    with path.open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def test_all(inputs, capsys):
    assert main(_args(inputs, "all")) == 0
    out = inputs["out"]
    for f in ("lines.csv", "units.csv", "location.csv", "summary.md", "report.json",
              "corrections_parameters.csv", "corrections_relocation.csv",
              "infotecnica_suspect.csv", "topology.json"):  # fmt: skip
        assert (out / f).exists(), f
    data = json.loads(capsys.readouterr().out)
    assert data["source_format"] == "plp" and data["case_wrong"] >= 3
    reloc = _read(out / "corrections_relocation.csv")
    assert list(reloc[0]) == ["central", "from_bar", "to_bar", "reason", "source",
                              "confidence", "source_format"]  # fmt: skip
    corr = _read(out / "corrections_parameters.csv")
    assert {c["element"] for c in corr} >= {"TER_GAMMA", "Gamma220->Delta220"}
    assert "## lines" in (out / "summary.md").read_text(encoding="utf-8")
    assert "## Topology" in (out / "summary.md").read_text(encoding="utf-8")


def test_fail_on(inputs):
    assert main(_args(inputs, "lines", "--fail-on", "case_wrong")) == 2
    assert main(_args(inputs, "units", "--fail-on", "any", "-v")) == 2
    anchors = inputs["network"] / "anchors.csv"
    anchors.write_text(
        "bar,bus_names,note\nOmega220,DELTA 220,test\n", encoding="utf-8"
    )
    assert main(_args(inputs, "location", "--anchors", str(anchors))) == 0


def test_fail_on_clean(inputs):
    assert main(["lines", str(inputs["peer"]), "--network", str(inputs["network"]),
                 "-o", str(inputs["out"]), "--fail-on", "case_wrong"]) == 0  # fmt: skip


def test_topology_only(inputs, capsys, monkeypatch, tmp_path):
    monkeypatch.chdir(tmp_path)
    assert main(["topology", str(inputs["case"])]) == 0
    assert (tmp_path / "gtopt_check_system_case" / "topology.json").exists()
    assert "topology_electrical_fatal" in capsys.readouterr().out


def test_errors(inputs, capsys):
    assert main(["lines", str(inputs["case"])]) == 1  # no --network
    assert "--network" in capsys.readouterr().err
    assert main(["lines", str(inputs["out"] / "missing.json"),
                 "--network", str(inputs["network"])]) == 1  # fmt: skip


def test_topology_hydro(inputs, monkeypatch):
    class _Rep:
        def as_dict(self):
            return {"severity": {"warning": 1}}

    hc = types.ModuleType("gtopt_reduce_network._hydro_check")
    hc.run_checks = lambda graph: _Rep()  # type: ignore[attr-defined]
    hg = types.ModuleType("gtopt_shared.hydro_graph")
    hg.build_hydro_graph = lambda planning, case_dir: object()  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "gtopt_reduce_network._hydro_check", hc)
    monkeypatch.setitem(sys.modules, "gtopt_shared.hydro_graph", hg)
    data = run_topology(inputs["case"])
    assert data["hydro"] == {"severity": {"warning": 1}}
    assert "hydro hygiene: warning 1" in "\n".join(topology_summary(data))


def test_topology_without_hydro(inputs, monkeypatch):
    monkeypatch.setitem(sys.modules, "gtopt_reduce_network._hydro_check", None)
    data = run_topology(inputs["case"])
    assert data["hydro"] is None
    assert "not available" in "\n".join(topology_summary(data))
    assert topology_summary({})[-1].startswith("- hydro")


def test_report_helpers(tmp_path):
    rows = [{"class": "DIFF_X;DIFF_R", "pmax": "5", "verdict": "infotecnica_suspect",
             "line": "L1"}, {"class": "OK", "pmax": "x"}]  # fmt: skip
    assert classes(rows) == {"DIFF_X": 1, "DIFF_R": 1, "OK": 1}
    assert suspects(rows, "lines")[0]["element"] == "L1"
    md = summary_md("c", "plp", {"units": rows, "lines": rows, "none": []}, ["x"])
    assert "| DIFF_X | 1 | 5 |" in md and md.rstrip().endswith("x")
    write_csv(tmp_path / "a.csv", rows)
    assert _read(tmp_path / "a.csv")[0]["line"] == "L1"


def test_module_main(inputs, monkeypatch):
    monkeypatch.setattr(sys, "argv", ["x", "topology", str(inputs["case"]), "-o",
                                      str(inputs["out"])])  # fmt: skip
    with pytest.raises(SystemExit) as exc:
        import runpy  # pylint: disable=import-outside-toplevel

        runpy.run_module("gtopt_check_system", run_name="__main__")
    assert exc.value.code == 0


def test_warnings_and_calibrate(inputs, capsys, caplog):
    assert main(_args(inputs, "all", "--warn-x-rel", "0.01", "--warn-x-abs", "0")) == 0
    data = json.loads(capsys.readouterr().out)
    assert data["warnings"]["WARNING"] >= 1
    out = inputs["out"]
    warns = _read(out / "warnings.csv")
    devs = _read(out / "deviations.csv")
    assert devs and warns and {w["level"] for w in warns} <= {"WARNING", "INFO"}
    assert any(w["field"] == "x" for w in warns)
    assert any("deviation" in r.message for r in caplog.records)
    assert "## Warnings" in (out / "summary.md").read_text(encoding="utf-8")
    assert main(["calibrate", str(out), "--by-class"]) == 0
    text = capsys.readouterr().out
    assert "| x | all |" in text and "suggested" in text
    assert main(["calibrate", str(out / "missing")]) == 1
