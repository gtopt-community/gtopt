# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Façade, CLI, legacy profile and mapping reports."""

from __future__ import annotations

import csv
import json
import shutil
from pathlib import Path

import pytest

from pf2gtopt import __version__
from pf2gtopt.main import build_options, main, make_parser
from pf2gtopt.pf2gtopt import (
    convert_pf_case,
    dgs_stem,
    resolve_dgs_file,
    validate_pf_case,
)
from pf2gtopt.tests.dgs_builder import DgsBuilder


def _rows(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


def test_convert_writes_everything(synthetic_path: Path, tmp_path: Path) -> None:
    paths = convert_pf_case({"input": synthetic_path, "output_dir": tmp_path / "out"})
    assert set(paths) == {
        "planning",
        "network",
        "stab_repairs",
        "dynamics",
        "report",
        "classes",
        "skipped",
        "bus_map",
        "element_map",
    }
    planning = json.loads(paths["planning"].read_text(encoding="utf-8"))
    assert planning["system"]["name"] == "synthetic"
    side = json.loads(paths["dynamics"].read_text(encoding="utf-8"))
    assert side["planning"] == "synthetic.json"
    assert side["network"] == "synthetic.net.json"
    net = json.loads(paths["network"].read_text(encoding="utf-8"))
    assert net["options"]["s_base"] == 100.0
    assert {g["uid"] for g in net["generator_array"]} <= {
        g["uid"] for g in planning["system"]["generator_array"]
    }
    bus_map = _rows(paths["bus_map"])
    b1 = [r for r in bus_map if r["bus_name"] == "B1"]
    assert sorted(r["pf_terminal_id"] for r in b1) == ["101", "102", "103"]
    assert {r["terminal"] for r in b1} == {"B1", "J1"}
    assert not any(r["bus_name"] == "TR3_star" for r in bus_map)
    elems = _rows(paths["element_map"])
    assert {"line_array", "generator_array", "demand_array"} == {
        r["gtopt_array"] for r in elems
    }
    classes = _rows(paths["classes"])
    assert {
        "pf_class": "ElmShnt",
        "outcome": "merged",
        "reason": "into Bus.shunt_q",
        "count": "3",
    } in classes
    skipped = _rows(paths["skipped"])
    assert {r["name"] for r in skipped} >= {"L5", "VSC1", "LdDead"}
    report = paths["report"].read_text(encoding="utf-8")
    assert "## Node-breaker collapse" in report
    assert "Couplers (ElmCoup): 4, closed and merged: 2" in report
    assert "### Unmapped models" in report
    assert "S1; Norte" not in report or "\\|" not in report


def test_default_output_dir_and_no_dynamics(
    synthetic_path: Path, tmp_path: Path
) -> None:
    src = tmp_path / "case.dgs"
    shutil.copy(synthetic_path, src)
    paths = convert_pf_case({"input": src, "no_dynamics": True, "name": "nm"})
    assert paths["planning"] == tmp_path / "gtopt_case" / "nm.json"
    assert "dynamics" not in paths
    assert "Dynamic models" not in paths["report"].read_text(encoding="utf-8")
    # directory input
    paths = convert_pf_case({"input": tmp_path, "no_dynamics": True})
    assert paths["planning"] == tmp_path / "gtopt_case" / "case.json"


def test_resolve_dgs_file(tmp_path: Path, caplog: pytest.LogCaptureFixture) -> None:
    with pytest.raises(FileNotFoundError, match="does not exist"):
        resolve_dgs_file(tmp_path / "nope")
    with pytest.raises(FileNotFoundError, match="no .dgs files"):
        resolve_dgs_file(tmp_path)
    for name in ("b.dgs", "a.DGS.xz", "c.txt"):
        (tmp_path / name).write_text("x")
    assert resolve_dgs_file(tmp_path).name == "a.DGS.xz"
    assert "2 .dgs files" in caplog.text
    assert resolve_dgs_file(tmp_path, "b").name == "b.dgs"
    with pytest.raises(ValueError, match="matched no file"):
        resolve_dgs_file(tmp_path, "zzz")
    with pytest.raises(ValueError, match="is ambiguous"):
        resolve_dgs_file(tmp_path, ".dgs")
    assert dgs_stem(Path("x/a.DGS.xz")) == "a"
    assert dgs_stem(Path("a.dgs")) == "a"
    assert dgs_stem(Path("a.txt")) == "a"


def test_validate(synthetic_path: Path, tmp_path: Path) -> None:
    assert validate_pf_case({"input": synthetic_path})
    assert not validate_pf_case({"input": tmp_path / "none.dgs"})
    empty = tmp_path / "empty.dgs"
    b = DgsBuilder()
    b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)"], [1, "A"])
    empty.write_text(b.render(), encoding="utf-8")
    assert not validate_pf_case({"input": empty})
    with pytest.raises(ValueError, match="'input' option is required"):
        convert_pf_case({})


def test_cli_convert_and_legacy_profile(synthetic_path: Path, tmp_path: Path) -> None:
    out = tmp_path / "o"
    main(
        [
            str(synthetic_path),
            "-o",
            str(out),
            "--legacy-profile",
            "powerfactory",
            "--ac-check",
            "report",
            "--dispatch",
            "opf",
            "--reference-unit",
            "Grid",
            "-l",
            "WARNING",
            "--dsl-limit-order",
            "low-up",
            "--stab-island",
            "all",
        ]
    )
    planning = json.loads((out / "synthetic.json").read_text(encoding="utf-8"))
    names = {b["name"] for b in planning["system"]["bus_array"]}
    assert "Dead" in names  # keep_dead_islands from the profile
    lines = {ln["name"]: ln for ln in planning["system"]["line_array"]}
    assert lines["TR1"]["phase_shift_deg"] == pytest.approx(150.0)
    assert "tmax_ab" in lines["L1"]  # explicit --dispatch opf wins
    model = planning["options"]["model_options"]
    assert model["ac_check"] == "report" and model["ac_check_q_limits"] is False
    gens = {g["name"]: g for g in planning["system"]["generator_array"]}
    assert gens["G1"]["pmin"] == 100.0
    bus_uid = {b["uid"]: b for b in planning["system"]["bus_array"]}
    assert bus_uid[gens["Grid"]["bus"]].get("type") == "slack"
    side = json.loads((out / "synthetic.dyn.json").read_text(encoding="utf-8"))
    assert side["tgov1_array"]


def test_cli_info_validate_errors(
    synthetic_path: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    main(["--info", "-i", str(synthetic_path)])
    out = capsys.readouterr().out
    assert "DGS version     : 7.0 (cp1252)" in out
    assert "ElmTerm         : 12" in out
    assert "project         : pf2gtopt synthetic test system" in out
    with pytest.raises(SystemExit) as exc:
        main(["--validate", str(synthetic_path)])
    assert exc.value.code == 0
    with pytest.raises(SystemExit) as exc:
        main([str(tmp_path / "missing.dgs")])
    assert exc.value.code == 1
    assert "error:" in capsys.readouterr().err
    with pytest.raises(SystemExit) as exc:
        main([])
    assert exc.value.code == 2
    with pytest.raises(SystemExit):
        main(["-V"])
    assert __version__ in capsys.readouterr().out


def test_info_without_banner(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    b = DgsBuilder(version=None, banner=())
    b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)", "uknom(r)"], [1, "A", 20])
    path = tmp_path / "x.dgs"
    path.write_text(b.render(), encoding="utf-8")
    main(["--info", str(path), "--source-version", "6.0"])
    out = capsys.readouterr().out
    assert "DGS version     : ? (utf-8-sig); PowerFactory ?" in out
    assert "project" not in out


def test_parser_help_mentions_profile() -> None:
    text = make_parser().format_help()
    assert "--legacy-profile" in text and "powerfactory" in text


def test_cli_pq_fixed_q_flag() -> None:
    """PQ units keep their load-flow Q unless --no-pq-fixed-q."""
    parser = make_parser()
    assert build_options(parser.parse_args(["x.dgs"]))["pq_fixed_q"] is True
    args = parser.parse_args(["x.dgs", "--no-pq-fixed-q"])
    assert build_options(args)["pq_fixed_q"] is False


@pytest.mark.parametrize("fix", [False, True])
def test_convert_reports_suspect_units_and_unmodeled_share(
    synthetic_path: Path, tmp_path: Path, fix: bool
) -> None:
    text = synthetic_path.read_text(encoding="cp1252")
    row = ";7.0;0;0.003;0.15;"
    assert text.count(row) == 1
    src = tmp_path / "synthetic.dgs"
    src.write_text(text.replace(row, ";7.0;0;0.3;0.15;"), encoding="cp1252")
    paths = convert_pf_case(
        {"input": src, "output_dir": tmp_path / "out", "fix_suspect_units": fix}
    )
    side = json.loads(paths["dynamics"].read_text(encoding="utf-8"))
    # no rated voltage in the DGS: no ohm reading, kept even with the fix
    assert side["genrou_array"][0]["ra"] == 0.3
    rows = [r for r in _rows(paths["stab_repairs"]) if r["kind"] == "suspect_unit"]
    assert len(rows) == 1 and rows[0]["name"] == "G1"
    assert "unit unknown" in rows[0]["detail"]
    report = paths["report"].read_text(encoding="utf-8")
    assert "### Suspect machine data (`suspect_unit`)" in report
    assert "- Generators without a machine model: " in report
    assert "simulated as `constant_power`" in report
    # the network repair section never lists the suspect units
    net_part = report.split("## Stability network repairs")
    assert len(net_part) == 1 or "suspect_unit" not in net_part[1]


def test_cli_fix_suspect_units_flag() -> None:
    args = make_parser().parse_args(["x.dgs"])
    assert args.fix_suspect_units is False
    args = make_parser().parse_args(["x.dgs", "--fix-suspect-units"])
    assert args.fix_suspect_units is True
