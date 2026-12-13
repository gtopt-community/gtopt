"""XM water values -> boundary cut (``sddp2gtopt --water-values-from``).

The workbook layout mimics XM's long-term SDDP export
(``LP_*.xlsm``): sheet ``VALOR MARGINAL AGUA`` with
``E<name>`` columns and sheet ``Evo Embalses`` with ``A<name>`` columns
(useful-volume fraction), one dated row per month, statistic ``Prom.``.
"""

from __future__ import annotations

import csv
import datetime as dt
import json
from pathlib import Path

import openpyxl
import pytest

from sddp2gtopt.main import main
from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import (
    BOUNDARY_CUTS_FILE,
    _cumulative_pf,
    build_sddp_planning,
)
from sddp2gtopt.xm_water_values import (
    MWH_PER_HM3_PER_PF,
    XmWaterValues,
    horizon_end_month,
    normalise_name,
    parse_month,
    read_xm_water_values,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _sheet(wb: openpyxl.Workbook, title: str, label: str, cols: list[tuple]) -> None:
    """XM graph-export layout: title, unit label, names, ETAPA, monthly rows.

    ``cols`` = ``[(name, stat, {(year, month): value})]``.
    """
    ws = wb.create_sheet(title)
    for _ in range(3):
        ws.append([None])
    ws.append([title])
    ws.append(["  ", label, 0])
    ws.append(["  ", *[1 for _ in cols]])
    ws.append(["  ", *[name for name, _, _ in cols]])
    ws.append(["ETAPA    ", *[stat for _, stat, _ in cols]])
    months = sorted({k for _, _, vals in cols for k in vals})
    for y, m in months:
        ws.append([dt.datetime(y, m, 1), *[vals.get((y, m)) for _, _, vals in cols]])


def _workbook(path: Path, *, evo: bool = True) -> Path:
    wb = openpyxl.Workbook()
    wb.remove(wb.active)
    _sheet(wb, "Balance Del SIN", "GWh", [("Hidro", "Prom.", {(2030, 4): 1.0})])
    _sheet(
        wb,
        "VALOR MARGINAL AGUA",
        "kUSD/hm3       ",
        [
            (
                "EEMBALSE                  ",
                "Prom.  ",
                {(2030, 3): 30.0, (2030, 4): 40.0},
            ),
            ("EOTRO                     ", "Prom.  ", {(2030, 3): 1.0, (2030, 4): 2.0}),
        ],
    )
    if evo:
        _sheet(
            wb,
            "Evo Embalses",
            "%",
            [
                ("AEMBALSE", "Prom.", {(2030, 3): 0.2, (2030, 4): 0.5}),
                ("AEMBALSE", "Desv.", {(2030, 3): 0.9, (2030, 4): 0.9}),
            ],
        )
    wb.save(path)
    return path


def test_normalise_and_parse_month() -> None:
    assert normalise_name("la tasajera") == normalise_name("LA_TASAJERA")
    assert parse_month("2018-05") == (2018, 5)
    for bad in ("2018-13", "2018/05", "may"):
        with pytest.raises(ValueError):
            parse_month(bad)


def test_horizon_end_month() -> None:
    # weekly stage starting 21 May 2018, 168 h -> ends in May
    assert horizon_end_month((2018, 5, 21), 2018, 21, 168.0) == (2018, 5)
    # a week crossing into June ends in June
    assert horizon_end_month((2018, 5, 28), 2018, 22, 168.0) == (2018, 6)
    # undated (monthly) stage: its own calendar month
    assert horizon_end_month(None, 2030, 4, 720.0) == (2030, 4)


def test_read_month_and_end_volumes(tmp_path: Path) -> None:
    wv = read_xm_water_values(_workbook(tmp_path / "xm.xlsx"), 2030, 4)
    assert wv.values == {"EMBALSE": 40.0, "OTRO": 2.0}
    assert wv.end_fraction == {"EMBALSE": 0.5}  # Desv. column ignored
    assert wv.label == "kUSD/hm3"
    assert wv.units == "usd_mwh"
    # truncated PSR names (12 chars incl. the XM prefix) still match
    trunc = XmWaterValues(2030, 4, "usd_mwh", values={"ALTOANCHICA": 41.0})
    assert trunc.lookup(trunc.values, "ALTOANCHICAY") == 41.0
    assert trunc.lookup(trunc.values, "ALTO") is None


def test_read_errors(tmp_path: Path) -> None:
    path = _workbook(tmp_path / "xm.xlsx")
    with pytest.raises(ValueError, match="no row for 2031-01"):
        read_xm_water_values(path, 2031, 1)
    with pytest.raises(ValueError, match="units"):
        read_xm_water_values(path, 2030, 4, units="cop")
    empty = openpyxl.Workbook()
    empty.save(tmp_path / "empty.xlsx")
    with pytest.raises(ValueError, match="no sheet"):
        read_xm_water_values(tmp_path / "empty.xlsx", 2030, 4)


def _cut_rows(text: str) -> list[dict[str, str]]:
    return list(csv.DictReader(text.splitlines()))


def test_cut_usd_mwh_uses_cumulative_production_factor(tmp_path: Path) -> None:
    case = load_sddp_block_case(CASE)
    wv = read_xm_water_values(_workbook(tmp_path / "xm.xlsx"), 2030, 4)
    planning, _ = build_sddp_planning(case, name="t", water_values=wv)
    fcf = planning["system"]["future_cost_array"]
    assert fcf == [
        {"uid": 1, "name": "fcf", "cuts_file": BOUNDARY_CUTS_FILE, "mode": "combined"}
    ]
    # Embalse (fp 1.0) turbines into Pasada (fp 0.8): cumulative 1.8 MW/(m3/s)
    hydro_gen = {h.code: h.name for h in case.hydros}
    assert _cumulative_pf(case, hydro_gen, 9101, 1) == pytest.approx(1.8)
    (row,) = _cut_rows(planning["_boundary_cuts"])
    per_hm3 = 40.0 * 1.8 * MWH_PER_HM3_PER_PF
    assert float(row["r_Embalse"]) == pytest.approx(-per_hm3)
    # linearised at XM's mean end volume: vmin + 0.5 (emax - vmin)
    assert float(row["rhs"]) == pytest.approx(per_hm3 * (10.0 + 0.5 * 100.0))
    assert any("boundary cut: XM water values" in n for n in case.skipped)


def test_cut_kusd_hm3_and_eini_fallback(tmp_path: Path) -> None:
    case = load_sddp_block_case(CASE)
    path = _workbook(tmp_path / "xm.xlsx", evo=False)
    wv = read_xm_water_values(path, 2030, 4, units="kusd_hm3")
    planning, _ = build_sddp_planning(case, name="t", water_values=wv)
    (row,) = _cut_rows(planning["_boundary_cuts"])
    assert float(row["r_Embalse"]) == pytest.approx(-40000.0)
    assert float(row["rhs"]) == pytest.approx(40000.0 * 60.0)  # eini


def test_end_volume_month_missing_falls_back_to_eini(tmp_path: Path) -> None:
    path = _workbook(tmp_path / "xm.xlsx")
    wb = openpyxl.load_workbook(path)
    ws = wb["Evo Embalses"]
    ws.delete_rows(ws.max_row)  # drop the 2030-04 row
    wb.save(path)
    wv = read_xm_water_values(path, 2030, 4)
    assert not wv.end_fraction
    assert wv.values["EMBALSE"] == 40.0


def test_no_matching_reservoir_means_no_cut() -> None:
    case = load_sddp_block_case(CASE)
    wv = XmWaterValues(2030, 4, "usd_mwh", values={"NADA": 10.0})
    planning, _ = build_sddp_planning(case, name="t", water_values=wv)
    assert "future_cost_array" not in planning["system"]
    assert "_boundary_cuts" not in planning


def test_cli_writes_relocatable_boundary_cut(tmp_path: Path) -> None:
    out = tmp_path / "gtopt_case"
    xlsx = _workbook(tmp_path / "xm.xlsx")
    main(["-i", str(CASE), "-o", str(out), "--water-values-from", str(xlsx)])
    planning = json.loads((out / "gtopt_case.json").read_text(encoding="utf-8"))
    (fcf,) = planning["system"]["future_cost_array"]
    assert fcf["cuts_file"] == BOUNDARY_CUTS_FILE
    assert "_boundary_cuts" not in planning
    (row,) = _cut_rows((out / BOUNDARY_CUTS_FILE).read_text(encoding="utf-8"))
    # horizon ends 2030-04 -> the April value (40), not March (30)
    assert float(row["r_Embalse"]) == pytest.approx(-40.0 * 1.8 * MWH_PER_HM3_PER_PF)


def test_cli_explicit_month(tmp_path: Path) -> None:
    out = tmp_path / "gtopt_case"
    xlsx = _workbook(tmp_path / "xm.xlsx")
    main(
        [
            "-i",
            str(CASE),
            "-o",
            str(out),
            "--water-values-from",
            str(xlsx),
            "--water-values-month",
            "2030-03",
        ]
    )
    (row,) = _cut_rows((out / BOUNDARY_CUTS_FILE).read_text(encoding="utf-8"))
    assert float(row["r_Embalse"]) == pytest.approx(-30.0 * 1.8 * MWH_PER_HM3_PER_PF)
