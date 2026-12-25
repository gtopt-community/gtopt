# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of ``gtopt_private_eval price-taker`` (synthetic wide CSVs)."""

from __future__ import annotations

import csv
import json
import zipfile
from pathlib import Path

import numpy as np
import pytest

from gtopt_private_eval.main import main as cli_main
from gtopt_private_eval import price_taker as pt

HOURS = 8760


def _write_wide(path: Path, cols: list[np.ndarray], month: bool = True) -> None:
    """hpne-gs66 layout: month;day;hour;label;_1;..;_S (or 4 dummy cols)."""
    months = np.repeat(np.arange(1, 13), pt.MONTH_HOURS)
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh, delimiter=";", lineterminator="\n")
        head = ["month" if month else "m", "day", "hour", "Hours/Scenarios"]
        w.writerow(head + [f"_{k + 1}" for k in range(len(cols))])
        for h in range(HOURS):
            w.writerow([months[h], 1, h % 24, "x"] + [f"{c[h]:.6g}" for c in cols])


def _series(seed: int, n: int = 2) -> list[np.ndarray]:
    rng = np.random.default_rng(seed)
    return [rng.uniform(0.0, 1.0, HOURS) for _ in range(n)]


@pytest.fixture(name="files")
def _files(tmp_path: Path) -> dict[str, Path]:
    hod = np.arange(HOURS) % 24
    price = [50.0 + 40.0 * np.sin(hod / 24 * 2 * np.pi) + 10 * k for k in range(2)]
    # a slightly negative SDDP price in every January 05:00 hour
    price[1][(hod == 5) & (np.arange(HOURS) < 744)] = -0.3
    solar = [
        np.clip(np.sin((hod - 6) / 12 * np.pi), 0.0, None) * (0.8 + 0.1 * k)
        for k in range(2)
    ]
    out = {
        "price": tmp_path / "p.csv",
        "wind": tmp_path / "w.csv",
        "solar": tmp_path / "s.csv",
    }
    _write_wide(out["price"], price)
    _write_wide(out["wind"], _series(1))
    _write_wide(out["solar"], solar)
    return out


def test_read_wide_month_column_and_position(
    files: dict[str, Path], tmp_path: Path
) -> None:
    s = pt.read_wide(str(files["price"]))
    assert s.values.shape == (HOURS, 2)
    assert s.scenarios == ["_1", "_2"]
    assert s.month[0] == 1 and s.month[-1] == 12
    nomonth = tmp_path / "n.csv"
    _write_wide(nomonth, _series(2, 1), month=False)
    s2 = pt.read_wide(str(nomonth))
    assert np.array_equal(s2.month, s.month)


def test_read_wide_zip_member(files: dict[str, Path], tmp_path: Path) -> None:
    arc = tmp_path / "a.zip"
    with zipfile.ZipFile(arc, "w") as zf:
        zf.write(files["price"], "3. spot.csv")
    s = pt.read_wide(f"{arc}::3. spot.csv")
    assert s.values.shape == (HOURS, 2)


def test_read_wide_errors(tmp_path: Path) -> None:
    short = tmp_path / "short.csv"
    short.write_text("a;b;c;d\n1;2;3;4\n", encoding="utf-8")
    with pytest.raises(ValueError, match="no scenario columns"):
        pt.read_wide(str(short))
    rows = tmp_path / "rows.csv"
    rows.write_text("a;b;c;d;_1\n1;2;3;4;5\n", encoding="utf-8")
    with pytest.raises(ValueError, match="no 'month' column"):
        pt.read_wide(str(rows))
    nan = tmp_path / "nan.csv"
    nan.write_text("month;b;c;d;_1\n1;2;3;4;\n", encoding="utf-8")
    with pytest.raises(ValueError, match="missing values"):
        pt.read_wide(str(nan))


def test_reduce_none_is_hourly(files: dict[str, Path]) -> None:
    price = pt.read_wide(str(files["price"]))
    prof = {"wind": pt.read_wide(str(files["wind"]))}
    red = pt.reduce_series(price, prof, reduce="none", scenarios=1)
    assert red.duration.shape == (HOURS,)
    assert red.price["spot"].shape == (1, HOURS)
    chk = pt.revenue_check(price, prof, red)
    assert chk["wind"]["revenue_error_pct"] == pytest.approx(0.0, abs=1e-9)


def test_month_hour_capture_is_exact(files: dict[str, Path]) -> None:
    price = pt.read_wide(str(files["price"]))
    prof = {k: pt.read_wide(str(files[k])) for k in ("wind", "solar")}
    red = pt.reduce_series(price, prof)
    assert red.duration.sum() == pytest.approx(HOURS)
    assert set(red.price) == {"wind", "solar"}
    chk = pt.revenue_check(price, prof, red)
    for k in ("wind", "solar"):
        assert chk[k]["revenue_error_pct"] == pytest.approx(0.0, abs=1e-9)
        assert chk[k]["energy_case_mwh"] == pytest.approx(chk[k]["energy_mwh"])
    # solar is zero at night: those cells fall back to the mean price
    assert np.isfinite(red.price["solar"]).all()


def test_month_hour_spot_loses_covariance(files: dict[str, Path]) -> None:
    price = pt.read_wide(str(files["price"]))
    prof = {"solar": pt.read_wide(str(files["solar"]))}
    red = pt.reduce_series(price, prof, pricing="spot")
    assert set(red.price) == {"spot"}
    chk = pt.revenue_check(price, prof, red)
    assert chk["solar"]["energy_case_mwh"] == pytest.approx(chk["solar"]["energy_mwh"])


def test_reduce_errors(files: dict[str, Path]) -> None:
    price = pt.read_wide(str(files["price"]))
    prof = {"w": pt.read_wide(str(files["wind"]))}
    with pytest.raises(ValueError, match="unknown reduce"):
        pt.reduce_series(price, prof, reduce="week")
    with pytest.raises(ValueError, match="unknown pricing"):
        pt.reduce_series(price, prof, pricing="mean")
    bad = pt.Series(prof["w"].values[:, :1], prof["w"].month, ["_1"])
    with pytest.raises(ValueError, match="shape"):
        pt.reduce_series(price, {"w": bad})
    gap = pt.Series(
        price.values, np.where(price.month == 2, 3, price.month), price.scenarios
    )
    with pytest.raises(ValueError, match="no hours"):
        pt.reduce_series(
            gap, {"w": pt.Series(prof["w"].values, gap.month, ["_1", "_2"])}
        )


def test_build_case_price_taker_structure(files: dict[str, Path]) -> None:
    price = pt.read_wide(str(files["price"]))
    prof = {k: pt.read_wide(str(files[k])) for k in ("wind", "solar")}
    red = pt.reduce_series(price, prof)
    case = pt.build_case(red, {"wind": 2.0, "solar": 1.0}, {"wind": {"wacc": 0.08}})
    sysd = case["system"]
    gens = {g["name"]: g for g in sysd["generator_array"]}
    dems = {d["name"]: d for d in sysd["demand_array"]}
    assert dems["load_wind"]["lmax"] == pytest.approx(3.0)
    # the market unit never reaches a bound: capacity 2 x load
    assert gens["market_wind"]["capacity"] == pytest.approx(6.0)
    assert gens["wind"]["wacc"] == 0.08
    assert len(gens["market_solar"]["gcost"]) == 2  # scenarios
    assert len(gens["market_solar"]["gcost"][0][0]) == 288  # blocks
    profs = {p["generator"]: p for p in sysd["generator_profile_array"]}
    assert profs["wind"]["scost"] > 0.3  # above the -0.3 price
    sim = case["simulation"]
    assert sum(s["probability_factor"] for s in sim["scenario_array"]) == pytest.approx(
        1.0
    )
    assert case["options"]["model_options"]["use_single_bus"] is False


def test_cli_writes_case(
    files: dict[str, Path], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "case.json"
    rc = cli_main(
        [
            "price-taker",
            "--price",
            str(files["price"]),
            "--profile",
            f"wind={files['wind']}",
            "--capacity",
            "wind=3",
            "--finance",
            "wind.overnight_capcost=1e6",
            "--scenarios",
            "1",
            "--price-scale",
            "0.2",
            "--pricing",
            "spot",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    case = json.loads(out.read_text(encoding="utf-8"))
    gens = {g["name"]: g for g in case["system"]["generator_array"]}
    assert gens["wind"]["overnight_capcost"] == 1e6
    assert gens["wind"]["capacity"] == 3.0
    assert len(case["simulation"]["scenario_array"]) == 1
    assert case["options"]["model_options"]["use_single_bus"] is True
    assert "capture price" in capsys.readouterr().out


def test_cli_json_and_errors(
    files: dict[str, Path], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "c.json"
    base = [
        "--price",
        str(files["price"]),
        "--profile",
        f"solar={files['solar']}",
        "-o",
        str(out),
    ]
    assert pt.main([*base, "--json"]) == 0
    assert '"revenue_exact"' in capsys.readouterr().out
    assert pt.main([*base, "--finance", "nope.wacc=0.1"]) == 2
    assert pt.main([*base, "--capacity", "solar"]) == 2
    assert (
        pt.main(
            [
                "--price",
                str(tmp_path / "missing.csv"),
                "--profile",
                "a=b",
                "-o",
                str(out),
            ]
        )
        == 2
    )
    assert "price-taker: error" in capsys.readouterr().err
