# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line, writer, published-reference reader, end-to-end solve."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS
from ose2gtopt.main import apply_profile, main, make_parser
from ose2gtopt.reference import read_reference
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line
from ose2gtopt.writer import line_loss_flags, write_case


def test_info(
    flat_dir: Path, case_map_dir: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main(["info", str(flat_dir)]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["layout"] == "flat" and "bars" in out["tables"]
    assert main(["info", str(case_map_dir), "--case", "Case Full"]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["cases"] == ["Case Full", "Case Reduced"] and out["case"] == "Case Full"


def test_errors(tmp_path: Path, flat_dir: Path) -> None:
    assert main(["info", str(tmp_path)]) == 2
    assert (
        main(
            [
                "convert",
                str(flat_dir),
                "-o",
                str(tmp_path / "x"),
                "--last-stage",
                "2005-01",
            ]
        )
        == 2
    )
    with pytest.raises(SystemExit):
        main(
            [
                "convert",
                str(flat_dir),
                "-o",
                str(tmp_path / "x"),
                "--last-stage",
                "2007-13",
            ]
        )


def test_simulations_must_be_positive(
    tmp_path: Path, flat_dir: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """--simulations < 1 fails cleanly instead of a confusing downstream error."""
    for bad in ("0", "-1"):
        with caplog.at_level("ERROR"):
            assert (
                main(
                    [
                        "convert",
                        str(flat_dir),
                        "-o",
                        str(tmp_path / "x"),
                        "--simulations",
                        bad,
                    ]
                )
                == 2
            )
        assert "--simulations must be >= 1" in caplog.text
        caplog.clear()


def test_runtime_error_is_reported_cleanly(
    tmp_path: Path,
    flat_dir: Path,
    caplog: pytest.LogCaptureFixture,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """A singular reduction matrix (scipy splu RuntimeError) exits 2, no traceback."""

    def _boom(args: argparse.Namespace) -> int:
        raise RuntimeError("Factor is exactly singular")

    monkeypatch.setattr("ose2gtopt.main._convert", _boom)
    with caplog.at_level("ERROR"):
        assert main(["convert", str(flat_dir), "-o", str(tmp_path / "x")]) == 2
    assert "Factor is exactly singular" in caplog.text


def test_convert_writes_case(tmp_path: Path, flat_dir: Path) -> None:
    out = tmp_path / "mini"
    rc = main(
        [
            "convert",
            str(flat_dir),
            "-o",
            str(out),
            "--last-stage",
            "2007-02",
            "--simulations",
            "1",
            "--method",
            "monolithic",
            "--no-line-losses",
            "--no-kirchhoff",
            "--max-iterations",
            "5",
            "--scale-objective",
            "1",
            "--irrigation-fail-cost",
            "100",
            "--min-volume-cost",
            "10",
            "--no-filtration",
        ]
    )
    assert rc == 0
    plan = json.loads((out / "mini.json").read_text())
    assert plan["options"]["model_options"]["scale_objective"] == 1.0
    assert len(plan["simulation"]["stage_array"]) == 1
    table = pq.read_table(out / "Generator" / "pmax.parquet")
    assert table.schema.field("uid").type == "int32"
    assert set(table.column_names) == {"stage", "block", "uid", "value"}
    flows = pq.read_table(out / "Flow" / "discharge.parquet")
    assert "scenario" in flows.column_names
    report = json.loads((out / "ose2gtopt_report.json").read_text())
    assert report["summary"]["stages"] == 1 and report["issues"]


def test_reference(tmp_path: Path, flat_dir: Path) -> None:
    files = sorted((flat_dir / "Sal").glob("BarSisCMgEta*.csv"))
    table = read_reference(files).to_pylist()
    by_key = {(r["year"], r["month"], r["block"]): r for r in table}
    feb = by_key[(2007, 2, 0)]  # hydrological-year label 2006 -> calendar 2007
    assert feb["bar"] == "Norte 220" and feb["cmg_mean"] == pytest.approx(61.5)
    assert feb["energy_gwh"] == pytest.approx(67.2)
    apr = by_key[(2007, 4, 2)]  # block from the file name, April keeps the label
    assert apr["cmg_std"] == pytest.approx(5.0)
    out = tmp_path / "ref" / "reference.parquet"
    assert main(["reference", *map(str, files), "-o", str(out)]) == 0
    assert pq.read_table(out).num_rows == 3


def test_runpy_entry(monkeypatch: pytest.MonkeyPatch, flat_dir: Path) -> None:
    import runpy  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(sys, "argv", ["ose2gtopt", "info", str(flat_dir)])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("ose2gtopt", run_name="__main__")
    assert exc.value.code == 0


def test_module_entry(flat_dir: Path) -> None:
    proc = subprocess.run(
        [sys.executable, "-m", "ose2gtopt", "--version"],
        capture_output=True,
        text=True,
        check=False,
        cwd=Path(__file__).resolve().parents[2],
    )
    assert proc.returncode == 0 and "ose2gtopt" in proc.stdout
    assert flat_dir.is_dir()


@pytest.mark.integration
def test_solve_mini_case(tmp_path: Path, flat_dir: Path) -> None:
    gtopt = os.environ.get("GTOPT_BIN")
    if not gtopt or not Path(gtopt).exists():
        pytest.skip("GTOPT_BIN not set")
    out = tmp_path / "mini"
    assert (
        main(["convert", str(flat_dir), "-o", str(out), "--max-iterations", "10"]) == 0
    )
    proc = subprocess.run(
        [
            "bash",
            "-c",
            'ulimit -c unlimited; exec "$0" mini.json --solver highs',
            gtopt,
        ],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    status = (out / "results" / "solution.csv").read_text().splitlines()
    assert len(status) == 5 and all(",optimal," in line for line in status[1:])
    duals = pq.read_table(out / "results" / "Bus" / "balance_dual.parquet")
    assert duals.num_rows > 0


def _parse(argv: list[str]) -> argparse.Namespace:
    args = make_parser().parse_args(argv)
    apply_profile(args, argv)
    return args


def test_legacy_profile_toggles(flat_dir: Path) -> None:
    base = ["convert", str(flat_dir), "-o", "x"]
    assert _parse(base).raw_filtration is False
    assert _parse(base).legacy_profile is None
    legacy = _parse([*base, "--legacy-profile", "ose2000"])
    assert legacy.raw_filtration is True
    assert legacy.bess_profiles is True
    assert _parse(base).bess_profiles is False
    assert _parse(base).drop_planned is False
    assert _parse([*base, "--drop-planned"]).drop_planned is True
    assert (
        _parse(
            [*base, "--bess-round-trip-efficiency", "0.85"]
        ).bess_round_trip_efficiency
        == 0.85
    )
    assert _parse(base).cap_unlimited_lines is False
    assert _parse([*base, "--cap-unlimited-lines"]).cap_unlimited_lines is True
    assert _parse(base).default_line_rating is None
    assert _parse(base).no_irrigation_agreements is None
    assert _parse([*base, "--default-line-rating", "50"]).default_line_rating == 50.0
    assert _parse([*base, "--raw-filtration"]).raw_filtration is True
    # unlimited lines are lossless unless asked (or under ose2000)
    assert _parse(base).unlimited_line_loss_envelope is False
    assert _parse(
        [*base, "--unlimited-line-loss-envelope"]
    ).unlimited_line_loss_envelope
    assert legacy.unlimited_line_loss_envelope is True
    assert not _parse(
        [*base, "--legacy-profile", "ose2000", "--no-unlimited-line-loss-envelope"]
    ).unlimited_line_loss_envelope
    # the per-line overflow price of unlimited lines is gone (lossless)
    assert not hasattr(_parse(base), "unlimited_line_loss_overflow_cost")
    # reduction equivalents: the small guard, an explicit C, or gtopt's VOLL
    assert _parse(base).equivalent_loss_overflow_cost == LOSS_OVERFLOW_EPS
    assert (
        _parse(
            [*base, "--equivalent-loss-overflow-cost", "3"]
        ).equivalent_loss_overflow_cost
        == 3.0
    )
    assert (
        _parse(
            [*base, "--equivalent-loss-overflow-cost", "gtopt"]
        ).equivalent_loss_overflow_cost
        is None
    )
    for bad in ("-1", "nan", "voll"):
        with pytest.raises(SystemExit):
            _parse([*base, "--equivalent-loss-overflow-cost", bad])
    help_text = (
        make_parser()
        ._subparsers._group_actions[0]
        .choices[  # noqa: SLF001
            "convert"
        ]
        .format_help()
    )
    flat = " ".join(help_text.split())
    assert "Profile 'ose2000' applies:" in flat
    assert "Vol2Fil curves as published" in flat


def test_legacy_profile_explicit_flag_wins(
    flat_dir: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    args = make_parser().parse_args(
        ["convert", str(flat_dir), "-o", "x", "--legacy-profile", "ose2000"]
    )
    args.raw_filtration = False
    # typed on the command line (sys.argv): the profile leaves it alone
    monkeypatch.setattr(sys, "argv", ["ose2gtopt", "--raw-filtration"])
    apply_profile(args)
    assert args.raw_filtration is False


def test_convert_legacy_profile(tmp_path: Path, flat_dir: Path) -> None:
    out = tmp_path / "legacy"
    argv = [
        "convert",
        str(flat_dir),
        "-o",
        str(out),
        "--last-stage",
        "2007-02",
        "--legacy-profile",
        "ose2000",
        "--unlimited-line-loss-envelope",
    ]
    assert main(argv) == 0
    plan = json.loads((out / "legacy.json").read_text())
    assert "seepage_mode" not in plan["options"]["model_options"]


def test_agreement_list() -> None:
    # pylint: disable=import-outside-toplevel
    from ose2gtopt.main import _agreement_list

    assert not _agreement_list(None)
    assert _agreement_list("all") == ("all",)
    assert _agreement_list("") == ("all",)
    assert _agreement_list("laja, maule") == ("laja", "maule")


def test_line_loss_flags_follow_global() -> None:
    plan: dict[str, Any] = {
        "options": {"model_options": {"use_line_losses": True}},
        "system": {
            "line_array": [
                {"name": "lossy", "resistance": 1.0, "use_line_losses": True},
                {"name": "plain", "resistance": 1.0},
                {"name": "no_r", "reactance": 1.0},
                {"name": "off", "resistance": 1.0, "use_line_losses": False},
                {"name": "unlimited", "resistance": 1.0, "line_losses_mode": "none"},
            ]
        },
    }
    assert line_loss_flags(plan) == 2
    # an unlimited line: its own mode decides, no redundant flag
    unlimited = plan["system"]["line_array"][-1]
    assert unlimited == {
        "name": "unlimited",
        "resistance": 1.0,
        "line_losses_mode": "none",
    }
    lines = {ln["name"]: ln for ln in plan["system"]["line_array"]}
    assert "use_line_losses" not in lines["lossy"]
    assert lines["plain"]["use_line_losses"] is False
    assert lines["off"]["use_line_losses"] is False
    assert "use_line_losses" not in lines["no_r"]
    # global off: a lossy line would need an explicit true
    plan["options"]["model_options"]["use_line_losses"] = False
    plan["system"]["line_array"] = [
        {"name": "lossy", "resistance": 1.0, "use_line_losses": True},
        {"name": "plain", "resistance": 1.0},
    ]
    assert line_loss_flags(plan) == 1
    assert plan["system"]["line_array"][0]["use_line_losses"] is True
    assert "use_line_losses" not in plan["system"]["line_array"][1]
    # no options: gtopt's default (true) is the global value
    plan = {"system": {"line_array": [{"name": "x", "use_line_losses": True}]}}
    assert line_loss_flags(plan) == 0
    assert "use_line_losses" not in plan["system"]["line_array"][0]


def test_write_case_twice_keeps_line_losses(tmp_path: Path) -> None:
    # writing must not change the build: a second write once turned every
    # lossy line into an explicit use_line_losses false
    build = _build(
        [_bus(1, "A 220"), _bus(2, "B 220")], [_line(1, "A 220", "B 220", 10.0)]
    )
    line = build.planning["system"]["line_array"][0]
    line |= {"resistance": 1.0, "use_line_losses": True}
    texts = []
    for _ in range(2):
        path = write_case(build, tmp_path, "case")
        texts.append(path.read_text(encoding="utf-8"))
    assert texts[0] == texts[1]
    assert line["use_line_losses"] is True
    written = json.loads(texts[1])["system"]["line_array"][0]
    assert "use_line_losses" not in written


def test_convert_global_line_losses(tmp_path: Path, flat_dir: Path) -> None:
    out = tmp_path / "loss"
    args = ["convert", str(flat_dir), "-o", str(out), "--last-stage", "2007-02"]
    assert main([*args, "--simulations", "1", "--no-filtration"]) == 0
    plan = json.loads((out / "loss.json").read_text())
    assert plan["options"]["model_options"]["use_line_losses"] is True
    lines = plan["system"]["line_array"]
    # the lossy trunk carries no per-line flag: the global option rules it
    assert not any("use_line_losses" in ln for ln in lines)
    assert any(ln.get("loss_segments") for ln in lines)


def test_convert_n1_limits(tmp_path: Path, flat_dir: Path) -> None:
    assert make_parser().parse_args(["convert", "x", "-o", "y"]).n1_limits == "ose"
    out = tmp_path / "n1"
    args = ["convert", str(flat_dir), "-o", str(out), "--last-stage", "2007-02"]
    assert main([*args, "--no-filtration", "--n1-limits", "normal"]) == 0
    tmax = pq.read_table(out / "Line" / "tmax_ab.parquet").to_pydict()
    first = [
        v
        for u, s, b, v in zip(tmax["uid"], tmax["stage"], tmax["block"], tmax["value"])
        if (u, s, b) == (1, 1, 1)
    ]
    assert first == [300.0]
