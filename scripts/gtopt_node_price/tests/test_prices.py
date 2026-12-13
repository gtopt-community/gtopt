# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Node-price formulas.

The published reference values are from the CNE ITD PNCP July 2026
(https://www.cne.cl/tarificacion/electrica/precio-nudo-corto-plazo/):
FRC_TG = 0.008785, Pbpot Nogales 220 = 9.5330 US$/kW/month, PMB at
Polpaico 220 = 23.666 $/kWh, ΔPMB/PMM = -0.7450, band = 0.278.
"""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.parquet as pq
import pytest

from gtopt_node_price.main import main
from gtopt_node_price.prices import (
    BandRule,
    PriceBus,
    band_coefficient,
    basic_energy_price,
    crf_monthly,
    market_band,
    mean_basic_price,
    monthly_rate,
    peak_power_price,
    price_buses,
)


def test_published_power_and_band_values() -> None:
    assert crf_monthly(0.10, 25) == pytest.approx(0.008785, abs=5e-7)
    assert crf_monthly(0.10, 41) == pytest.approx(0.008138, abs=5e-7)
    assert crf_monthly(0.10, 48) == pytest.approx(0.008057, abs=5e-7)
    pbpot = peak_power_price(
        ctg=706.59, frc_tg=0.008785, cse=83.13, frc_se=0.008138, clt=15.27,
        frc_lt=0.008057, cf=1.048809, cfijo=1.279, mrt=0.10, fp=0.0044,
    )  # fmt: skip
    assert pbpot == pytest.approx(9.5330, abs=1e-3)  # inputs are rounded
    pmb = mean_basic_price(7.458, 9231.51, 0.7802)
    assert pmb == pytest.approx(23.666, abs=1e-3)  # inputs are rounded
    delta = pmb / 92.888 - 1
    assert delta == pytest.approx(-0.7450, abs=5e-4)  # ITD rounds PMB, PMM
    assert market_band(delta) == pytest.approx(0.278, abs=2e-4)


def test_formula_edges() -> None:
    assert monthly_rate(0.0) == 0.0
    assert crf_monthly(0.0, 10) == pytest.approx(1 / 120)
    assert market_band(0.1) == 0.05 and market_band(-0.9) == 0.30
    assert market_band(0.5, BandRule(slope=0.5, offset=0.0)) == 0.25
    with pytest.raises(ValueError):
        mean_basic_price(1.0, 1.0, 0.0)
    # inside the band: no change; below: raise to market (1 - band)
    assert band_coefficient(95.0, 100.0, 0.1, 50.0) == 1.0
    assert band_coefficient(30.0, 100.0, 0.1, 20.0) == pytest.approx(
        (90.0 - 10.0) / 20.0
    )
    assert band_coefficient(150.0, 100.0, 0.1, 100.0) == pytest.approx(
        (110.0 - 50.0) / 100.0
    )
    with pytest.raises(ValueError):
        band_coefficient(1.0, 1.0, 0.1, 0.0)
    assert price_buses(None, ["b", "a", "b"]) == [
        PriceBus.same("a"),
        PriceBus.same("b"),
    ]
    assert price_buses({"p": ("c", "e")}, []) == [PriceBus("p", "c", "e")]


def _table() -> pa.Table:
    """3 months x 2 blocks; bus a: CMg 10·month + block, energy month·block."""
    rows = []
    for year, month in ((2026, 9), (2026, 10), (2026, 11), (2026, 12)):
        for block in (1, 2):
            for bus, add in (("a", 0.0), ("b", 100.0)):
                rows.append(
                    {
                        "bus": bus, "year": year, "month": month, "block": block,
                        "interval": block, "cmg_mean": 10.0 * month + block + add,
                        "energy_mwh": float(month * block),
                    }
                )  # fmt: skip
    return pa.Table.from_pylist(rows)


def _expected(
    cmg_add: float, months: tuple[int, ...], rate: float, blocks=(1, 2)
) -> float:
    r = monthly_rate(rate)
    num = den = 0.0
    for i, month in enumerate(months):
        for block in blocks:
            e = month * block * (1 + r) ** -i
            num += (10.0 * month + block + cmg_add) * e
            den += e
    return num / den


def test_basic_energy_price() -> None:
    table = _table()
    out = basic_energy_price(
        table, [PriceBus.same("a"), PriceBus("p", "b", "a"), PriceBus.same("zz")],
        start=(2026, 10), months=2, annual_rate=0.10,
    ).to_pylist()  # fmt: skip
    a, p, zz = out
    assert a["pbe"] == pytest.approx(_expected(0.0, (10, 11), 0.10))
    assert a["months_used"] == 2
    assert p["pbe"] == pytest.approx(_expected(100.0, (10, 11), 0.10))
    assert zz["pbe"] is None and zz["energy"] == 0.0
    doubled = basic_energy_price(
        table, [PriceBus.same("a")], start=(2026, 10), months=2, factor=2.0
    ).to_pylist()[0]
    assert doubled["pbe"] == pytest.approx(2 * a["pbe"])


def test_basic_energy_price_by_group() -> None:
    out = basic_energy_price(
        _table(), [PriceBus.same("a")], start=(2026, 10), months=3, group="interval"
    ).to_pylist()
    assert [r["interval"] for r in out] == [1, 2]
    assert out[1]["pbe"] == pytest.approx(
        _expected(0.0, (10, 11, 12), 0.10, blocks=(2,))
    )


def test_requires_years() -> None:
    table = pa.Table.from_pylist(
        [{"bus": "a", "year": None, "month": 1, "cmg_mean": 1.0, "energy_mwh": 1.0}]
    )
    with pytest.raises(ValueError, match="first-month"):
        basic_energy_price(table, [PriceBus.same("a")], start=(2026, 1))


def test_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    src = tmp_path / "cmg.parquet"
    pq.write_table(_table(), src)
    assert main(["pbe", str(src), "--start", "2026-10", "--months", "2"]) == 0
    printed = capsys.readouterr().out.splitlines()
    assert printed[0].startswith("a\t") and len(printed) == 2
    mapping = tmp_path / "map.csv"
    pacsv.write_csv(
        pa.table(
            {"price_bus": ["p", "q"], "cmg_bus": ["b", "x"], "energy_bus": ["a", "x"]}
        ),
        mapping,
    )
    out = tmp_path / "o" / "pbe.csv"
    csv_src = tmp_path / "cmg.csv"
    pacsv.write_csv(_table(), csv_src)
    args = [
        "pbe",
        str(csv_src),
        "--start",
        "2026-10",
        "--map",
        str(mapping),
        "-o",
        str(out),
    ]
    assert main(args) == 0
    rows = pacsv.read_csv(out).to_pylist()
    assert rows[0]["bus"] == "p" and rows[0]["pbe"] == pytest.approx(
        _expected(100.0, (10, 11, 12), 0.1)
    )
    assert main(["pbe", str(src), "--start", "2026-10", "--map", str(mapping)]) == 0
    assert "q\tn/a" in capsys.readouterr().out
    peak = ["peak", "--ctg", "706.59", "--cse", "83.13", "--clt", "15.27",
            "--cf", "1.048809", "--cfijo", "1.279", "--mrt", "0.10", "--fp", "0.0044"]  # fmt: skip
    assert main(peak) == 0
    assert "9.53" in capsys.readouterr().out
    band = ["band", "--energy-price", "7.458", "--power-price", "9231.51",
            "--load-factor", "0.7802", "--market-price", "92.888"]  # fmt: skip
    assert main(band) == 0
    assert "band 0.278" in capsys.readouterr().out
    assert main([*band, "--theoretical-price", "28.565", "--energy-part", "20"]) == 0
    assert "energy coefficient" in capsys.readouterr().out
