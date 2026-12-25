# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI, writer and comparison tests (fake gtopt and AMEBA outputs)."""

from __future__ import annotations

import logging

import io
import json
import zipfile
from pathlib import Path

import pandas as pd
import pytest

from ameba2gtopt.compare import compare_case, find_planning, format_report
from ameba2gtopt.main import main


def _convert(package_dir: Path, out: Path, *extra: str) -> dict:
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
        *extra,
    ]
    assert main(argv) == 0
    return json.loads((out / "tiny.json").read_text(encoding="utf-8"))


def test_convert_writes_case(package_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "case"
    planning = _convert(package_dir, out)
    assert (out / "tiny" / "Demand" / "lmax.parquet").is_file()
    assert (out / "ameba_technology.csv").is_file()
    assert planning["options"]["input_directory"] == "tiny"
    assert "description" not in planning
    table = pd.read_parquet(out / "tiny" / "Demand" / "lmax.parquet")
    assert list(table.columns) == ["stage", "block", "uid", "value"]


def test_legacy_profile(
    package_dir: Path, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.INFO, logger="ameba2gtopt"):
        planning = _convert(package_dir, tmp_path / "leg", "--legacy-profile", "ameba")
    assert "year_weighting=ameba" in caplog.text
    assert "demand_loss_allowance=0.03" in caplog.text
    # gtopt rejects unknown planning members
    assert set(planning) == {"options", "simulation", "system"}
    cons = {c["name"] for c in planning["system"]["user_constraint_array"]}
    assert "secondary_vre_up" not in cons  # the tiny case has no rsreq
    names = {f["name"] for f in planning["system"]["flow_array"]}
    assert "Emb_Big_nonphysical" in names
    # an explicit flag wins over the profile
    caplog.clear()
    with caplog.at_level(logging.INFO, logger="ameba2gtopt"):
        _convert(
            package_dir,
            tmp_path / "leg2",
            "--legacy-profile",
            "ameba",
            "--year-weighting",
            "fill",
        )
    assert "year_weighting=ameba" not in caplog.text


def test_cli_errors(package_dir: Path, tmp_path: Path) -> None:
    assert main(["convert", str(tmp_path / "none"), "-o", str(tmp_path / "x")]) == 2
    assert (
        main(
            ["convert", str(package_dir), "-o", str(tmp_path / "y"), "--years", "1999"]
        )
        == 2
    )
    with pytest.raises(SystemExit):
        main(["convert", str(package_dir), "-o", str(tmp_path / "z"), "--years", "a,b"])


def _parquet(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    frame = pd.DataFrame(rows, columns=["stage", "block", "uid", "value"])
    frame.to_parquet(path)


def _fake_output(case: Path, planning: dict) -> Path:
    out = case / "output"
    system = planning["system"]
    gen = {g["name"]: g["uid"] for g in system["generator_array"]}
    bat = {b["name"]: b["uid"] for b in system["battery_array"]}
    line = {x["name"]: x["uid"] for x in system["line_array"]}
    # stages: 1,2 = 2020; 3,4 = 2025 (two blocks each)
    _parquet(
        out / "Generator" / "capainst_sol.parquet",
        [
            (3, 0, gen["Wind_new"], 120.0),
            (4, 0, gen["Wind_new"], 120.0),
            (3, 0, gen["CSP_new_field"], 250.0),
        ],
    )
    _parquet(
        out / "Battery" / "capainst_sol.parquet",
        [(3, 0, bat["ESS_4h"], 200.0), (4, 0, bat["ESS_4h"], 200.0)],
    )
    _parquet(out / "Line" / "capainst_sol.parquet", [(3, 0, line["L_NS_new"], 300.0)])
    _parquet(
        out / "Generator" / "generation_sol.parquet",
        [(1, 1, gen["Coal1"], 100.0), (3, 5, gen["Wind_new"], 50.0)],
    )
    _parquet(out / "Battery" / "fout_sol.parquet", [(3, 5, bat["ESS_4h"], 9.0)])
    (out / "Battery").mkdir(exist_ok=True)
    pd.DataFrame(
        {"stage": [3], "block": [6], "uid": [bat["ESS_4h"]], "value": [10.0]}
    ).to_csv(out / "Battery" / "finp_sol.csv", index=False)
    _parquet(out / "Bus" / "balance_dual.parquet", [(1, 1, 1, 40.0), (1, 2, 1, 20.0)])
    return out


def _zip(path: Path, name: str, frame: pd.DataFrame) -> None:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr(name, frame.to_csv(index=False))
    path.write_bytes(buf.getvalue())


def _fake_reference(ref: Path) -> None:
    ref.mkdir()
    pd.DataFrame(
        {
            "scenario": "H1",
            "time": ["2021-01-01-00:00", "2025-01-01-00:00", "2030-01-01-00:00"],
            "generator": ["a", "b", "c"],
            "value [MW]": [10.0, 20.0, 5.0],
            "busbar": "North",
            "technology": ["Wind", "ESS", "Wind"],
        }
    ).to_csv(ref / "x_Generation investment [MW].csv", index=False)
    pd.DataFrame(
        {
            "scenario": "H1",
            "time": ["2024-01-01-00:00"],
            "branch": ["l"],
            "value [MW]": [100.0],
            "initial_busbar": "a",
            "final_busbar": "b",
        }
    ).to_csv(ref / "x_Transmission investment [MW].csv", index=False)
    rows = [(y, s, b) for y, s in ((2020, 1), (2025, 13)) for b in (1, 2)]
    _zip(
        ref / "id-di_system.csv.zip",
        "di_system.csv",
        pd.DataFrame(
            {
                "year": [r[0] for r in rows],
                "stage_id": [r[1] for r in rows],
                "block_id": [r[2] for r in rows],
                "Coal gen [GW]": 1.0,
                "Renewable gen [GW]": 9.0,
            }
        ),
    )
    pd.DataFrame(
        {
            "element_name": "North",
            "year": [r[0] for r in rows],
            "stage_id": [r[1] for r in rows],
            "block_id": [r[2] for r in rows],
            "Marginal price [USD/MWh]": [10.0, 30.0, 50.0, 50.0],
        }
    ).to_csv(ref / "id-di_marginal_cost.csv", index=False)


def test_compare(package_dir: Path, tmp_path: Path) -> None:
    case = tmp_path / "case"
    planning = _convert(package_dir, case)
    _fake_output(case, planning)
    ref = tmp_path / "ref"
    _fake_reference(ref)
    csv_dir = tmp_path / "tables"
    argv = [
        "compare",
        str(case),
        "--reference",
        str(ref),
        "--ameba-input",
        str(package_dir),
        "--csv-dir",
        str(csv_dir),
    ]
    assert main(argv) == 0
    blocks = pd.DataFrame(
        {
            "stage": [1, 1, 13, 13],
            "block": [1, 2, 1, 2],
            "duration": [31.0, 31.0, 31.0, 31.0],
        }
    )
    tables = compare_case(case, ref, blocks=blocks)
    inv = tables["gen_inv"]
    assert inv.loc[2025, "Wind gtopt"] == pytest.approx(120.0)
    assert inv.loc[2025, "ESS gtopt"] == pytest.approx(50.0)
    assert inv.loc[2025, "Wind ameba"] == pytest.approx(10.0)
    assert inv.loc[2025, "ESS ameba"] == pytest.approx(20.0)
    assert tables["tx_inv"].loc[2025, "Transmission ameba"] == pytest.approx(100.0)
    assert tables["tx_inv"].loc[2025, "Transmission gtopt"] == pytest.approx(300.0)
    twh = tables["gen_twh"]
    assert twh.loc[2020, "Coal ameba"] == pytest.approx(0.062)
    assert twh.loc[2020, "Coal gtopt"] > 0
    assert twh.loc[2025, "ESS gtopt"] < 0
    assert "Renewable ameba" not in twh
    assert tables["cmg"].loc[2020, "CMg ameba"] == pytest.approx(20.0)
    assert tables["cmg"].loc[2020, "CMg gtopt"] > 0
    assert (csv_dir / "cmg.csv").is_file()
    text = format_report(tables)
    assert "USD/MWh" in text and "[MW]" in text
    # gtopt only
    alone = compare_case(case, None)
    assert "Wind gtopt" in alone["gen_inv"]
    assert main(["compare", str(case)]) == 0


def test_find_planning_errors(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError, match="one planning JSON"):
        find_planning(tmp_path)


def test_module_entry_point(monkeypatch: pytest.MonkeyPatch) -> None:
    import runpy  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr("sys.argv", ["ameba2gtopt", "--help"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("ameba2gtopt", run_name="__main__")
    assert exc.value.code == 0


@pytest.mark.parametrize(
    ("flag", "value"),
    [
        ("--discount-rate", "-1"),
        ("--discount-rate", "nan"),
        ("--hours-per-block", "5"),
        ("--hours-per-block", "0"),
        ("--months", "1,13"),
        ("--demand-loss-allowance", "1.0"),
        ("--scale-objective", "inf"),
        ("--last-year-span", "0"),
        ("--secondary-reserve-vre", "nan,0.2"),
    ],
)
def test_check_options_rejects_out_of_range(
    flag: str, value: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options gave rc 0 for values the conversion
    rejects; now rc 2 naming the option, without reading the package."""
    with pytest.raises(SystemExit) as exc:
        main(["convert", "no-such-dir", "-o", "out", flag, value, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_after_subcommand_shows_profile(
    capsys: pytest.CaptureFixture[str],
) -> None:
    """[regresión] ``convert ... --check-options`` was rejected; with
    --legacy-profile it prints the profile's toggles."""
    with pytest.raises(SystemExit) as exc:
        main(["convert", "no-such-dir", "-o", "out", "--legacy-profile", "ameba",
              "--check-options"])  # fmt: skip
    assert exc.value.code == 0
    opts = json.loads(capsys.readouterr().out)["options"]
    assert opts["year_weighting"] == "ameba"
    assert opts["demand_loss_allowance"] == 0.03
    assert "year_weighting=ameba" in opts["legacy_toggles"]
