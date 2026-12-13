# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PBE of the CNE ITD PNCP January 2024 from the published OSE2000 outputs.

Fixture ``data/pncp_itd_2024_01_5bars.parquet``: an extract of the CNE
workbook ``02-Calcula-PNCP.xlsx`` (sheets "CMg PNudo" and "Energia
PNudo"; expected marginal cost in USD/MWh and energy, GWh -> MWh, per
bar, month and block) for five price bars over the 48 months from the
price start April 2024, plus the price-bar -> (CMg bar, energy bar) map
of sheet "PNCP Energia" (``data/pncp_itd_2024_01_5bars_map.csv``).
Source (public CNE document, no licence stated, cited by URL):
https://www.cne.cl/wp-content/uploads/2024/02/02-Calcula-PNCP.xlsx

Reference: Tabla 31 of the ITD PNCP Ene-2024 (RE CNE 73/2024),
https://www.cne.cl/wp-content/uploads/2024/02/ITD-PNCP-Ene-2024.xlsx ,
in $/kWh at 886.61 $/US$ with the voltage-regulation factor
Frv = 1.01658 that the process still applied.  The table rounds to
0.001 $/kWh; the recomputation must match within that rounding.
"""

from __future__ import annotations

from pathlib import Path

import pyarrow.csv as pacsv
import pyarrow.parquet as pq
import pytest

from gtopt_node_price.main import main
from gtopt_node_price.prices import PriceBus, basic_energy_price

DATA = Path(__file__).parent / "data"
TABLE = DATA / "pncp_itd_2024_01_5bars.parquet"
MAP = DATA / "pncp_itd_2024_01_5bars_map.csv"
START = (2024, 4)
DOLAR = 886.61  # CLP per USD, ITD PNCP Ene-2024
FRV = 1.01658  # voltage-regulation factor, ITD PNCP Ene-2024
#: Tabla 31, ITD PNCP Ene-2024: PBE in $/kWh (CLP)
TABLA31_CLP_KWH = {
    "Parinacota 220": 37.595,
    "Crucero 220": 35.630,
    "Polpaico 220": 27.552,
    "Charrua 220": 24.892,
    "Puerto Montt 220": 22.648,
}


def _buses() -> list[PriceBus]:
    return [
        PriceBus(r["price_bus"], r["cmg_bus"], r["energy_bus"])
        for r in pacsv.read_csv(MAP).to_pylist()
    ]


def _pbe_clp_kwh() -> dict[str, float]:
    res = basic_energy_price(pq.read_table(TABLE), _buses(), start=START, factor=FRV)
    return {r["bus"]: r["pbe"] * DOLAR / 1000.0 for r in res.to_pylist()}


def test_pbe_matches_tabla31() -> None:
    got = _pbe_clp_kwh()
    assert set(got) == set(TABLA31_CLP_KWH)
    for name, published in TABLA31_CLP_KWH.items():
        assert got[name] == pytest.approx(published, abs=6e-4), name


def test_pbe_uses_48_months_of_every_bar() -> None:
    res = basic_energy_price(pq.read_table(TABLE), _buses(), start=START)
    assert res.column("months_used").to_pylist() == [48] * 5


def test_pbe_bar_structure() -> None:
    """North-to-south price structure: the ratios to Polpaico 220 (the
    reference bar of the band) follow Tabla 31 to the table's rounding."""
    got = _pbe_clp_kwh()
    ref = TABLA31_CLP_KWH["Polpaico 220"]
    for name, published in TABLA31_CLP_KWH.items():
        assert got[name] / got["Polpaico 220"] == pytest.approx(
            published / ref, abs=5e-5
        ), name
    # the far north is dearer than the centre, the south cheaper
    assert got["Parinacota 220"] > got["Crucero 220"] > got["Polpaico 220"]
    assert got["Polpaico 220"] > got["Charrua 220"] > got["Puerto Montt 220"]


def test_cli_pbe(tmp_path: Path) -> None:
    out = tmp_path / "pbe.csv"
    rc = main(
        [
            "pbe",
            str(TABLE),
            "--start",
            "2024-04",
            "--map",
            str(MAP),
            "--factor",
            str(FRV),
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    rows = {r["bus"]: r["pbe"] for r in pacsv.read_csv(out).to_pylist()}
    for name, published in TABLA31_CLP_KWH.items():
        assert rows[name] * DOLAR / 1000.0 == pytest.approx(published, abs=6e-4)
