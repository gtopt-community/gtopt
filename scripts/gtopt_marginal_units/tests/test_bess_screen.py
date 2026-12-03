# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end tests of ``gtopt-marginal-units bess-screen`` on synthetic data."""

from __future__ import annotations

import json

import numpy as np
import openpyxl
import pandas as pd
import pytest

from gtopt_marginal_units import bess_screen as bs
from gtopt_marginal_units.main import cli
from gtopt_marginal_units.tests.bess_fixtures import (
    DUCK,
    bus_prices,
    hourly_table,
    planning,
    write_output,
)


@pytest.fixture(name="sources")
def fixture_sources(tmp_path):
    out = write_output(
        tmp_path / "run",
        planning(3, n_scen=3),
        bus_prices(3),
        n_scen=3,
        scen_scale=[1.0, 1.5, 2.0],
    )
    hourly = tmp_path / "hist.parquet"
    hourly_table(4).to_parquet(hourly)
    csv = tmp_path / "hist.csv"
    hourly_table(2).to_csv(csv, index=False)
    return out, hourly, csv


def test_cli_full_run(sources, tmp_path, capsys):
    out, hourly, csv = sources
    extra = tmp_path / "extra.json"
    extra.write_text(
        json.dumps(
            {
                "system": {
                    "battery_array": [
                        {"name": "n", "bus": "Alfa220", "pmax_discharge": 5.0}
                    ]
                }
            }
        )
    )
    weights = tmp_path / "w.json"
    weights.write_text(json.dumps({"arb_4h_usd_mw_yr": 1.0, "bess_mw_nearby": -0.5}))
    res = tmp_path / "res"
    rc = cli(
        [
            "bess-screen",
            "--gtopt-output",
            f"model={out}",
            "--hourly-prices",
            f"hist={hourly}",
            "--hourly-prices",
            str(csv),
            "--source-weight",
            "hist=2",
            "--extra-batteries",
            str(extra),
            "--weights",
            str(weights),
            "--top",
            "2",
            "--annex",
            "3",
            "-v",
            "-o",
            str(res),
        ]
    )
    assert rc == 0
    printed = capsys.readouterr().out
    assert "| rank | bus |" in printed
    ranking = pd.read_csv(res / "ranking.csv")
    assert list(ranking["rank"]) == [1, 2, 3]
    # the hourly sources' duck curve is matched onto Alfa220 (weight 2)
    assert ranking.iloc[0]["bus"] == "Alfa220"
    assert {"hist:arb_4h_usd_mw_yr", "hist:bus_matched", "hist:match"} <= set(
        ranking.columns
    )
    assert "hist.csv:score" in ranking.columns or "hist:score" in ranking.columns
    cand = pd.read_csv(res / "candidates.csv")
    assert list(cand.columns[:8]) == [
        "bus",
        "bus_uid",
        "bus_name",
        "power_mw",
        "energy_mwh",
        "duration_h",
        "type",
        "name",
    ]
    assert (cand["type"] == "bess").all() and len(cand) == 2
    assert cand["efficiency"].iloc[0] == pytest.approx(0.88)
    agree = pd.read_csv(res / "agreement.csv")
    assert set(agree["source"]) == {"hist", "hist.csv"}
    md = (res / "bess_screen.md").read_text()
    assert "## Top 2" in md and "Source agreement" in md
    wb = openpyxl.load_workbook(res / "bess_screen.xlsx")
    assert {"top", "candidates", "sensitivity", "distribution", "prof_model"} <= set(
        wb.sheetnames
    )
    assert wb["prof_model"]._charts and wb["distribution"]._charts
    assert "hydro_model" in wb.sheetnames  # 3 scenarios
    metrics = pd.read_csv(res / "metrics_model.csv")
    assert "arb_4h_dry_usd_mw_yr" in metrics.columns
    assert metrics.set_index("bus").loc["Alfa220", "bess_mw_nearby"] == pytest.approx(
        35.0
    )


def test_cli_hourly_only_and_no_excel(sources, tmp_path):
    _out, hourly, _csv = sources
    res = tmp_path / "r2"
    rc = cli(
        [
            "bess-screen",
            "--hourly-prices",
            str(hourly),
            "--min-kv",
            "200",
            "--durations",
            "4",
            "--no-excel",
            "-o",
            str(res),
        ]
    )
    assert rc == 0
    ranking = pd.read_csv(res / "ranking.csv")
    assert list(ranking["bus"]) == ["ALFA__________220"]
    assert not (res / "bess_screen.xlsx").exists()
    cand = pd.read_csv(res / "candidates.csv")
    assert cand["duration_h"].iloc[0] == pytest.approx(4.0)


def test_cli_errors(sources, tmp_path):
    _out, hourly, _csv = sources
    res = str(tmp_path / "e")
    assert cli(["bess-screen", "-o", res]) == 2
    assert (
        cli(
            [
                "bess-screen",
                "--hourly-prices",
                f"a={hourly}",
                "--hourly-prices",
                f"a={hourly}",
                "-o",
                res,
            ]
        )
        == 2
    )
    assert (
        cli(
            [
                "bess-screen",
                "--hourly-prices",
                str(hourly),
                "--source-weight",
                "zz=1",
                "-o",
                res,
            ]
        )
        == 2
    )
    assert (
        cli(
            [
                "bess-screen",
                "--hourly-prices",
                str(hourly),
                "--planning",
                "p.json",
                "-o",
                res,
            ]
        )
        == 2
    )
    assert (
        cli(["bess-screen", "--gtopt-output", str(tmp_path / "missing"), "-o", res])
        == 2
    )
    with pytest.raises(ValueError):
        bs._weights("[]")
    assert bs._weights(None) == bs.DEFAULT_WEIGHTS
    assert bs._weights('{"a": 1}') == {"a": 1.0}
    with pytest.raises(ValueError):
        bs.screen([], bs.ScreenConfig())


def test_cli_cen_source_and_planning_override(tmp_path, monkeypatch):
    out = write_output(tmp_path / "run", planning(2), bus_prices(2))
    plan_path = tmp_path / "case.json"
    plan_path.write_text((out / "planning.json").read_text())
    table = hourly_table(2)
    monkeypatch.setattr(bs._bess_cen, "load_hourly", lambda path: table)
    res = tmp_path / "r3"
    rc = cli(
        [
            "bess-screen",
            "--gtopt-output",
            f"m={out}",
            "--planning",
            f"m={plan_path}",
            "--block-hour-map",
            str(tmp_path / "none.parquet"),
            "--cen-cmg",
            "cen=x",
            "--no-excel",
            "-o",
            str(res),
        ]
    )
    assert rc == 0
    assert (res / "bus_map_cen.csv").exists()


def test_fetch_cen_subcommand(monkeypatch, tmp_path, capsys):
    monkeypatch.setattr(
        bs._bess_cen, "fetch_months", lambda months, out: [f"{m}: ok" for m in months]
    )
    assert (
        cli(["bess-screen", "fetch-cen", "--months", "2609, 2610", "-o", str(tmp_path)])
        == 0
    )
    assert "2610: ok" in capsys.readouterr().out


def test_helpers():
    assert bs.suggested_power_mw(float("nan")) == 50.0
    assert bs.suggested_power_mw(None) == 50.0  # type: ignore[arg-type]
    assert bs.suggested_power_mw(66) == 20.0
    assert bs.suggested_power_mw(500) == 200.0
    assert (
        bs._fmt("x") == "n/a" and bs._fmt(float("nan")) == "n/a" and bs._fmt(3) == "3"
    )
    assert "arb4h n/a" in bs.rationale({}, [])
    assert "solar dip n/a;" in bs.rationale({"solar_depression": float("nan")}, [])
    assert "solar dip 50%" in bs.rationale({"solar_depression": 0.5}, [])
    src = bs._labelled("/a/b/", "gtopt")
    assert src.label == "b"
    table = pd.DataFrame({"bus": ["x"], "score": [0.5]})
    assert bs.make_candidates(table.iloc[0:0], bs.ScreenConfig()).empty
    assert bs._md_table(pd.DataFrame({"a": [np.nan, 1.0]})).count("|") == 8


def test_mapped_without_mapping():
    out = bs.ScreenOutput(
        pd.DataFrame(),
        {},
        pd.DataFrame(),
        pd.DataFrame(),
        pd.DataFrame(),
        pd.DataFrame(),
        {},
        {},
        bs.ScreenConfig(),
        [],
    )
    assert bs._mapped(out, "none", ["a"]) == ["a"]
    assert DUCK.shape == (24,)


def test_shape_correlation_and_diversified_candidates(sources, tmp_path):
    out, _hourly, _csv = sources
    dp = bs.load_source(bs.Source("m", "gtopt", out), bs.ScreenConfig())
    corr = bs.shape_correlation(dp)
    assert corr.loc["Beta110", "Beta110"] == pytest.approx(1.0)
    assert corr.loc["Alfa220", "Beta110"] == pytest.approx(0.0)  # flat bus
    table = pd.DataFrame(
        {
            "bus": ["Beta110", "Beta110", "Gamma066", "Other"],
            "rank": [1, 2, 3, 4],
            "score_combined": [0.9, 0.8, 0.7, 0.6],
            "kv": [110.0, 110.0, 66.0, np.nan],
        }
    )
    cfg = bs.ScreenConfig(top=2, diversify=0.99)
    cand = bs.make_candidates(table, cfg, [], corr)
    assert list(cand["bus"]) == ["Beta110", "Gamma066"]
    res = tmp_path / "div"
    assert (
        cli(
            [
                "bess-screen",
                "--gtopt-output",
                str(out),
                "--diversify",
                "0.5",
                "--top",
                "2",
                "--no-excel",
                "-o",
                str(res),
            ]
        )
        == 0
    )
    assert len(pd.read_csv(res / "candidates.csv")) == 2
