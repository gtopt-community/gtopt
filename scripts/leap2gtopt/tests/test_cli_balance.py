# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI, LEAP-results check and the balance report (fake gtopt output)."""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_shared.committed_csv import read_csv_frame
from leap2gtopt.balance import compare, read_balance
from leap2gtopt.fuels import load_catalog
from leap2gtopt.leap_check import check_against_results
from leap2gtopt.main import main, parse_years, resolve_slices
from leap2gtopt.model import LeapData, ResultRecord
from leap2gtopt.tests import synthetic


def test_parse_years() -> None:
    assert parse_years(None, [1, 2]) == [1, 2]
    assert parse_years("2020-2022, 2030", []) == [2020, 2021, 2022, 2030]
    with pytest.raises(ValueError):
        parse_years("2022-2020", [])


def test_resolve_slices(area_dir: Path, tmp_path: Path) -> None:
    assert resolve_slices("annual", LeapData())[0].hours == 8760.0
    assert resolve_slices("leap", LeapData())[0].name == "year"
    assert len(resolve_slices(str(area_dir / "area.xlsx"), LeapData())) == 4
    pd.DataFrame({"a": [1], "b": [2]}).to_csv(tmp_path / "none.csv", index=False)
    with pytest.raises(ValueError, match="no 'Slice'"):
        resolve_slices(str(tmp_path / "none.csv"), LeapData())


def test_convert_cli(
    area_dir: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "case"
    shape = tmp_path / "shape.json"
    shape.write_text(json.dumps(synthetic.LOAD_SHARE))
    rc = main(
        [
            "convert",
            str(area_dir / "area.xlsx"),
            str(area_dir / "results.xlsx"),
            "-o",
            str(out),
            "--scenario",
            "Reference",
            "--load-shape",
            str(shape),
            "--years",
            "2020-2022",
        ]
    )
    assert rc == 0
    check = read_csv_frame(out / "leap_check.csv")
    assert len(check) == 6
    assert check["rel_diff"].abs().max() < 1e-12
    assert (out / "case.json").exists()
    assert (
        main(
            ["convert", str(area_dir / "area.xlsx"), "-o", str(out), "--list-scenarios"]
        )
        == 0
    )
    assert "Policy\t(parent: Reference)" in capsys.readouterr().out
    assert (
        main(
            [
                "convert",
                str(area_dir / "area.xlsx"),
                "-o",
                str(out),
                "--scenario",
                "Nope",
            ]
        )
        == 2
    )
    assert main(["convert", str(area_dir / "results.xlsx"), "-o", str(out)]) == 2
    assert (
        main(
            [
                "convert",
                str(area_dir / "area.csv"),
                "-o",
                str(out),
                "--scenario-parent",
                "bad",
            ]
        )
        == 2
    )
    rc = main(
        [
            "convert",
            str(area_dir / "area.csv"),
            "-o",
            str(tmp_path / "csv"),
            "--scenario",
            "Policy",
            "--scenario-parent",
            "Policy=Reference",
            "--slices",
            "annual",
            "--no-expansion",
        ]
    )
    assert rc == 0
    d0 = pd.read_parquet(tmp_path / "csv" / "d0.parquet")
    got = d0[
        (d0["year"] == 2022)
        & (d0["sector"] == "Residential")
        & (d0["fuel"] == "electricity")
    ]
    exp = synthetic.expected_tj("Policy")[(2022, "Residential", "electricity")]
    assert float(got["value_tj"].iloc[0]) == pytest.approx(exp)


def test_inspect_cli(
    area_dir: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    import zipfile  # pylint: disable=import-outside-toplevel

    with zipfile.ZipFile(tmp_path / "a.leap", "w") as zf:
        zf.writestr("fuels.nx1", b"x")
    assert main(["inspect", str(tmp_path / "a.leap"), str(area_dir / "area.xlsx")]) == 0
    text = capsys.readouterr().out
    assert "NexusDB" in text and "scenarios: ['Policy', 'Reference']" in text
    assert main(["inspect", str(area_dir / "results.xlsx")]) == 0
    (tmp_path / "b.leap").write_bytes(b"junk")
    assert main(["convert", str(tmp_path / "b.leap"), "-o", str(tmp_path / "x")]) == 2


def test_leap_check_dimensions() -> None:
    final = pd.DataFrame(
        [
            [
                "S",
                "1",
                2020,
                "Ind",
                "",
                "Ind\\Heat\\Diesel",
                "diesel",
                "Diesel",
                "pending",
                2.0,
            ],
            [
                "S",
                "2",
                2020,
                "Ind",
                "",
                "Ind\\Heat\\Electricity",
                "electricity",
                "E",
                "electric",
                3.0,
            ],
        ],
        columns=[
            "scenario",
            "region",
            "year",
            "sector",
            "subsector",
            "branch",
            "fuel",
            "fuel_label",
            "route",
            "value_tj",
        ],
    )
    rec = {
        "variable": "Energy Demand Final Units",
        "scenario": "S",
        "unit": "TJ",
        "year": 2020,
    }
    results = [
        ResultRecord(
            branch="Demand\\Ind", dimension="Fuel", item="Diesel", value=2.0, **rec
        ),  # type: ignore[arg-type]
        ResultRecord(
            branch="Demand\\Ind\\Heat",
            dimension="Region",
            item="Región 2",
            value=3.0,
            **rec,
        ),  # type: ignore[arg-type]
        ResultRecord(
            branch="Demand",
            dimension="Branch",
            item="Ind",
            value=10.0,
            filters="Fuel: Electricidad",
            **rec,
        ),  # type: ignore[arg-type]
        ResultRecord(
            branch="Demand",
            dimension="Branch",
            item="Ind",
            value=0.0,
            filters="Fuel: Plasma",
            **rec,
        ),  # type: ignore[arg-type]
        ResultRecord(branch="Demand", dimension="Scenario", item="S", value=1.0, **rec),  # type: ignore[arg-type]
        ResultRecord(
            branch="Demand", dimension="Fuel", item="Plasma", value=0.0, **rec
        ),  # type: ignore[arg-type]
        ResultRecord("Emissions", "S", "Demand", "TJ", "Branch", "Ind", 2020, 1.0),
        ResultRecord(
            "Final Energy Demand", "S", "Demand", "Widgets", "Branch", "Ind", 2020, 1.0
        ),
    ]
    out = check_against_results(final, results, load_catalog())
    assert list(out["gtopt_tj"]) == [2.0, 3.0, 3.0, 0.0, 0.0]
    assert out["rel_diff"].iloc[2] == pytest.approx(-0.7)
    assert out["rel_diff"].iloc[3] == 0.0
    empty = check_against_results(final.iloc[:0], results, load_catalog())
    assert empty.empty


def _write_stream(out: Path, stem: str, frame: pd.DataFrame) -> None:
    path = out / f"{stem}.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(pa.Table.from_pandas(frame, preserve_index=False), path)


def test_balance_from_fake_output(area_dir: Path, tmp_path: Path) -> None:
    case = tmp_path / "case"
    assert (
        main(
            [
                "convert",
                str(area_dir / "area.xlsx"),
                "-o",
                str(case),
                "--scenario",
                "Reference",
                "--years",
                "2020",
                "--slices",
                "annual",
            ]
        )
        == 0
    )
    manifest = json.loads((case / "leap2gtopt_manifest.json").read_text())
    out = case / "output"
    mw = 1000.0 / 8760.0 / 3.6e-3  # 1000 TJ as MW over the year

    def long(uids: list[int], value: float) -> pd.DataFrame:
        return pd.DataFrame(
            {"scenario": 1, "stage": 1, "block": 1, "uid": uids, "value": value}
        )

    _write_stream(out, "Demand/load_sol", long([1, 2], mw))
    wide = pd.DataFrame(
        {
            "scenario": [1],
            "stage": [1],
            "block": [1],
            "uid:1": [0.0],
            "uid:2": [mw / 10],
        }
    )
    _write_stream(out, "Demand/fail_sol", wide)
    _write_stream(out, "Generator/generation_sol", long([1, 2, 3], mw))
    _write_stream(out, "GasDemand/load_sol", long([1, 2], 1.0))
    _write_stream(out, "GasSupply/flow_sol", long([1], 2.0))
    _write_stream(out, "GasTurbine/fuel_sol", long([1, 9], 1.0))
    bal = read_balance(case)
    tfc = bal[(bal["flow"] == "TFC") & (bal["carrier"] == "electricity")]
    assert tfc["value_tj"].sum() == pytest.approx(2000.0)
    unmet = bal[bal["flow"] == "UNMET"]
    assert unmet["value_tj"].sum() == pytest.approx(100.0)
    diesel_in = bal[(bal["flow"] == "TRANS_IN") & (bal["carrier"] == "diesel")]
    assert diesel_in["value_tj"].sum() == pytest.approx(-1000.0 / 0.35)
    gas_tj = 37.3 / 1000.0 * 8760.0
    assert bal[(bal["flow"] == "SUPPLY")]["value_tj"].sum() == pytest.approx(2 * gas_tj)
    assert bal[(bal["flow"] == "TRANS_IN") & (bal["carrier"] == "natural_gas")][
        "value_tj"
    ].sum() == pytest.approx(-gas_tj)
    pend = bal[bal["source"] == "d0"]
    assert set(pend["carrier"]) == {p["fuel"] for p in manifest["pending"]}
    ref = pd.DataFrame(
        {"year": [2020], "carrier": ["electricity"], "value_tj": [2500.0]}
    )
    cmp = compare(bal, ref)
    row = cmp[cmp["carrier"] == "electricity"].iloc[0]
    assert row["rel_diff"] == pytest.approx(-0.2)
    ref.to_csv(tmp_path / "ref.csv", index=False)
    assert main(["balance", str(case), "--reference", str(tmp_path / "ref.csv")]) == 0
    assert (case / "balance_vs_reference.csv").exists()


def test_module_entry(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    import runpy  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr("sys.argv", ["leap2gtopt", "--version"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("leap2gtopt", run_name="__main__")
    assert exc.value.code == 0
    assert "leap2gtopt" in capsys.readouterr().out
