# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for ``cen2gtopt heat-rate`` (CEN specific-consumption curves).

Every fixture is SYNTHETIC: made-up unit names and numbers laid out like
the ``pdftotext -layout`` text of a CEN establishment letter.  No CEN
data is stored in the repository and no network call is made.
"""

from __future__ import annotations

import json
import subprocess
import urllib.error
import zipfile
from email.message import Message
from datetime import date
from pathlib import Path
from typing import Any

import pytest

from cen2gtopt import _heatrate_cen as hc
from cen2gtopt import _heatrate_fetch as hf
from cen2gtopt import heat_rate as hr
from cen2gtopt.main import cli
from gtopt_shared import case_csv

# ---------------------------------------------------------------------------
# synthetic letters
# ---------------------------------------------------------------------------

LETTER_A = """\
                                                       Santiago, 3 de marzo de 2031
                                                                         DE 01234-31

                                 Ref.: Establecimiento del Consumo Específico
                                       Neto de la Central TER Ficticia F1.

Los parámetros presentados en el Anexo entrarán en vigencia a partir de las
00:00 horas del martes 11 de marzo de 2031.

Anexo 1: Parámetros de Consumo Específico Neto de Central TER Ficticia F1

    Tabla 1: Parámetros CEN Central TER Ficticia F1 TG – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             40,00           4.000,0
                             60,00           3.400,0
                             80,00           3.100,0
                             100,00          2.950,0

    Tabla 2: Parámetros CEN Central TER Ficticia F1 TG+TV – Combustible Gas

                              Natural
                       Potencia Neta [MW] CEN [kcal/kWh]
                             150,00          2.100,0
                             100,00          2.400,0
                             125,00          2.230,0
                             200,00          1.950,0
                             175,00          2.010,0

 Tabla 3: Parámetros CEN fuegos adicionales Central TER Ficticia F1 – Combustible Central
                     Gas Natural + GLP como fuego adicional
            Potencia Neta Marginal del FA (GLP) [MW] CEN [kcal/kWh]
                             20,0000                 2.500,0

 Tabla 4: Parámetros de Consumo Específico Unidad Ficticia F1 – Ciclo Combinado
                     Combustible Gas Natural + Fuegos Adicionales
                       Potencia Neta [MW] CEN [kcal/kWh]
                             10,00           2.400,00
"""

# An older letter of the same unit: its TG+TV gas table is superseded.
LETTER_OLD = """\
                                                       Santiago, 5 enero de 2029
                                                                         DE_00777-29
Ref.: Establecimiento del Consumo Específico Neto de la Central TER Ficticia F1,
en conformidad con el informe técnico de prueba (texto ficticio de relleno).
Tabla 1: Parámetros CEN Central TER Ficticia F1 TG+TV – Combustible Gas Natural
                       Potencia Neta [MW] CEN [kcal/kWh]
                             100,00          2.600,0
                             200,00          2.000,0
"""

LETTER_ODD = """\
                                                       Santiago, 9 de julio de 2030
                                                                         DE 04321-30
Tabla 1: Parámetros CEN Central TER Ficticia F2 – Ciclo Abierto Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           3.000,0
                             60,00           2,900,00 *
Tabla 2: Parámetros CEN Central TER Ficticia F2 – Ciclo Abierto Combustible Diésel
                       Potencia Neta [MW] CEN [kJ/kWh]
                             50,00           12.000,0
Tabla 3: Parámetros CEN Central TER Ficticia F2 – Ciclo Abierto Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           90.123
Tabla 4: Parámetros CEN Central TER Ficticia F2 – Ciclo Abierto
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           3.000,0
                             60,00           2.900,0
Tabla 5: Parámetros CEN Central TER Ficticia F2 – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           99.000,0
Tabla 6: Parámetros CEN Central TER Ficticia F2 – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                         sin datos
Tabla 7: Parámetros CEN Central TER Ficticia F2 – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           3.000,0
Tabla 8: Parámetros CEN – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           3.000,0
                             70,00           2.800,0
Tabla 9: Resultados sin encabezado de columnas
             texto
Tabla 10: Parámetros CEN Central TER Ficticia F2 – Combustible Diésel
                       Potencia Neta [MW] CEN [kcal/kWh]
                             50,00           3.000,0
                             x,yz            2.800,0
"""

LETTER_REPORT = "Informe técnico de pruebas.\n" + ("Texto del informe. " * 40)


def _rows(records: list[dict[str, Any]]) -> list[dict[str, str]]:
    """Point records as they come back from ``cen_points.csv``."""
    return [{k: "" if v is None else str(v) for k, v in r.items()} for r in records]


def _src(doc_id: int) -> dict[str, Any]:
    return {
        "doc_id": doc_id,
        "doc_name": f"doc{doc_id}",
        "zip_member": "",
        "api_unit_ids": "1 2",
    }


# ---------------------------------------------------------------------------
# numbers, dates, names
# ---------------------------------------------------------------------------


class TestNumbersAndDates:
    @pytest.mark.parametrize(
        ("token", "value", "note"),
        [
            ("5.557,0", 5557.0, ""),
            ("33,82", 33.82, ""),
            ("1962,76", 1962.76, ""),
            ("2,677,03", 2677.03, "comma_thousands"),
            ("12.345.678", 12345678.0, ""),
            ("1,234.5", 1234.5, "dot_decimal"),
            ("309.4796", 309.4796, "dot_decimal"),
            ("42", 42.0, ""),
        ],
    )
    def test_parse_es_number(self, token: str, value: float, note: str) -> None:
        got, got_note = hc.parse_es_number(token)
        assert got == pytest.approx(value)
        assert got_note == note

    @pytest.mark.parametrize("token", ["1.962", "1.23.4"])
    def test_ambiguous(self, token: str) -> None:
        assert hc.parse_es_number(token) == (None, "ambiguous")

    @pytest.mark.parametrize("token", ["abc", "12,", "", "-3"])
    def test_not_a_number(self, token: str) -> None:
        assert hc.parse_es_number(token) == (None, "not_a_number")

    def test_dates(self) -> None:
        assert hc.parse_es_date("Santiago, 14 septiembre de 2021") == date(2021, 9, 14)
        assert hc.parse_es_date("del 03 de febrero de 2026") == date(2026, 2, 3)
        assert hc.parse_es_date("00:00 horas del martes 4 de agosto de 2025") == date(
            2025, 8, 4
        )
        assert hc.parse_es_date("31 de febrero de 2025") is None
        assert hc.parse_es_date("12 de nada de 2025") is None

    def test_letter_ref(self) -> None:
        assert hc.normalize_letter_ref("DE 06230-22") == "DE06230-22"
        assert hc.normalize_letter_ref("DE_3413-26 foo") == "DE03413-26"
        assert hc.normalize_letter_ref("Nueva - Curva CEN.zip") is None

    def test_meta_without_dates(self) -> None:
        meta = hc.parse_letter_meta("sin fecha, vigencia pendiente")
        assert meta.letter_ref is None
        assert meta.letter_date is None
        assert meta.vigencia_date is None

    @pytest.mark.parametrize(
        ("title", "key"),
        [
            ("Central TER X CTM9 TG – Combustible Diésel", "OC"),
            ("Central TER X CTM9 TG+TV – Combustible Diésel", "CC"),
            ("Unidad X – Ciclo Cerrado Combustible Diésel", "CC"),
            ("Unidad X – Ciclo Combinado (TG01 + TV02) Combustible Diésel", "CC"),
            ("Central TER X 2TG+1TV – Combustible Gas Natural", "CC_2TG"),
            ("Unidad X – Ciclo Simple", "OC"),
            ("Central TER X – Combustible Diésel", "unit"),
            ("fuegos adicionales Central TER X – Combustible GNL", "unit+FA"),
            ("Unidad X – Ciclo Combinado Gas Natural + Fuegos Adicionales", "CC+FA"),
        ],
    )
    def test_configuration(self, title: str, key: str) -> None:
        assert hc.configuration_key(title) == key

    @pytest.mark.parametrize(
        ("text", "fuel"),
        [
            ("Combustible Gas Natural", "gas"),
            ("Combustible GNL", "gas"),
            ("Combustible Diésel", "diesel"),
            ("GLP", "lpg"),
            ("Fuel Oil N°6", "fuel_oil"),
            ("Carbón", "coal"),
            ("Biomasa", "biomass"),
            ("Diésel + GNL", "diesel"),
            ("sin combustible", None),
        ],
    )
    def test_fuel(self, text: str, fuel: str | None) -> None:
        assert hc.fuel_key(text) == fuel

    @pytest.mark.parametrize(
        ("title", "unit"),
        [
            ("Parámetros CEN Central TER Ficticia F1 TG – Combustible Diésel", "TER Ficticia F1"),
            ("Central TER Ficticia U9-TG1+TV1 – Combustible Diésel", "TER Ficticia U9"),
            ("Parámetros de Consumo Específico Unidad Ficticia II – Ciclo Abierto", "Ficticia II"),
            ("Parámetros Unidad Ficticia III Ciclo Combinado", "Ficticia III"),
            ("Parámetros CEN – Combustible Diésel", None),
            ("Parámetros Central – algo", None),
        ],
    )  # fmt: skip
    def test_unit_from_title(self, title: str, unit: str | None) -> None:
        assert hc.unit_from_title(title) == unit

    def test_unit_key(self) -> None:
        assert hc.unit_key("TER Ficticia F1") == hc.unit_key("Central Ficticia F1")
        assert hc.unit_key("Ficticia II") == "ficticia ii"

    def test_fa_fuel(self) -> None:
        assert hc.fa_fuel_key("GNL + GLP como fuego adicional", "", "gas") == "lpg"
        assert hc.fa_fuel_key(
            "x", "Potencia Neta Marginal del FA (GLP) [MW]", "gas"
        ) == ("lpg")
        assert hc.fa_fuel_key("x", "y", "gas") == "gas"


# ---------------------------------------------------------------------------
# tables and letters
# ---------------------------------------------------------------------------


class TestParseLetter:
    def test_letter_a(self) -> None:
        status, points, tables = hc.parse_letter(LETTER_A, _src(10))
        assert status == "ok"
        assert [t["status"] for t in tables] == ["ok", "ok", "ok", "ok"]
        t1, t2, t3, t4 = tables
        assert (t1["configuration"], t1["fuel"], t1["kind"]) == (
            "OC",
            "diesel",
            "curve",
        )
        assert t1["cen_unit"] == "TER Ficticia F1"
        assert (t2["configuration"], t2["fuel"], t2["n_points"]) == ("CC", "gas", 5)
        assert (t3["configuration"], t3["fuel"], t3["fa_fuel"], t3["kind"]) == (
            "unit+FA",
            "gas",
            "lpg",
            "incremental",
        )
        assert (t4["configuration"], t4["fa_fuel"], t4["kind"]) == (
            "CC+FA",
            "gas",
            "incremental",
        )
        assert t1["letter_ref"] == "DE01234-31"
        assert t1["letter_date"] == "2031-03-03"
        assert t1["vigencia_date"] == "2031-03-11"
        assert len(points) == 4 + 5 + 1 + 1
        p0 = points[0]
        assert p0["p_net_mw"] == pytest.approx(40.0)
        assert p0["cen_kcal_kwh"] == pytest.approx(4000.0)
        assert p0["doc_id"] == 10
        assert p0["api_unit_ids"] == "1 2"

    def test_odd_tables_are_strict(self) -> None:
        status, points, tables = hc.parse_letter(LETTER_ODD, _src(11))
        by_idx = {t["table_index"]: t for t in tables}
        assert by_idx[0]["status"] == "ok"
        assert "comma_thousands" in by_idx[0]["notes"]
        assert "marker *" in by_idx[0]["notes"]
        assert by_idx[1]["status"] == "unsupported_unit"
        assert by_idx[2]["status"] == "ambiguous_number"
        assert by_idx[3]["status"] == "no_fuel"
        assert by_idx[4]["status"] == "implausible_value"
        assert by_idx[5]["status"] == "bad_row"
        assert by_idx[6]["status"] == "single_point"
        assert by_idx[7]["status"] == "no_unit_name"
        assert by_idx[8]["status"] == "bad_row"
        assert len(tables) == 9  # "Tabla 9" has no column header
        assert status == "ok"
        # only ok / single_point tables yield points
        assert {p["table_index"] for p in points} == {0, 6}

    def test_dot_thousands_in_the_cen_column(self) -> None:
        text = (
            "Tabla 1: Parámetros CEN Central TER Ficticia F2 – Combustible Carbón\n"
            "                       Potencia Neta [MW] CEN [kcal/kWh]\n"
            "                             60,00           2.939\n"
            "                             90,00           2.710\n"
        )
        tab = hc.parse_tables(text)[0]
        assert tab.status == "ok"
        assert tab.points == [(60.0, 2939.0), (90.0, 2710.0)]
        assert any("dot_thousands" in n for n in tab.notes)
        # the power column has no such rule: 1.234 MW and 1234 MW both exist
        tab = hc.parse_tables(text.replace("60,00", "1.234"))[0]
        assert tab.status == "ambiguous_number"

    def test_scanned_and_tableless(self) -> None:
        assert hc.parse_letter("   \n  \x0c ") == ("no_text_needs_ocr", [], [])
        assert hc.parse_letter(LETTER_REPORT) == ("no_cen_table", [], [])

    def test_no_valid_table(self) -> None:
        text = (
            LETTER_REPORT
            + "\n"
            + LETTER_ODD.split("Tabla 2:")[1].join(["Tabla 2:", ""])
        )
        text = (
            LETTER_REPORT
            + "\nTabla 1: Parámetros CEN Central TER Z – Combustible Diésel\n"
        )
        text += "  Potencia Neta [MW] CEN [kJ/kWh]\n   50,0  12.000,0\n"
        status, points, tables = hc.parse_letter(text)
        assert status == "no_valid_table"
        assert not points
        assert tables[0]["status"] == "unsupported_unit"

    def test_title_interrupted_by_new_table(self) -> None:
        text = (
            LETTER_REPORT + "\nTabla 1: algo\nTabla 2: Parámetros CEN Central TER Z – "
        )
        text += "Combustible Diésel\n  Potencia Neta [MW] CEN [kcal/kWh]\n"
        text += "   50,0  3.000,0\n   60,0  2.900,0\n"
        _, _, tables = hc.parse_letter(text)
        assert len(tables) == 1
        assert tables[0]["status"] == "ok"

    def test_table_without_rows_at_end(self) -> None:
        text = LETTER_REPORT + "\nTabla 1: Parámetros CEN Central TER Z – "
        text += "Combustible Diésel\n  Potencia Neta [MW] CEN [kcal/kWh]\n\n"
        _, _, tables = hc.parse_letter(text)
        assert tables[0]["status"] == "no_rows"

    def test_header_missing_at_end_of_text(self) -> None:
        assert not hc.parse_tables("Tabla 1: título\nsigue")


# ---------------------------------------------------------------------------
# fuel curve
# ---------------------------------------------------------------------------


class TestFuelCurve:
    def test_affine_fuel_is_exact(self) -> None:
        # F = 1000 + 2000 P  ->  CEN = 1000/P + 2000
        pts = [(p, 1000.0 / p + 2000.0) for p in (50.0, 75.0, 100.0)]
        c = hc.build_fuel_curve(pts)
        assert c.slopes == pytest.approx([2000.0])
        assert c.noload == pytest.approx(1000.0)
        assert c.breakpoints == pytest.approx([100.0])
        assert c.hull_points == 2  # collinear middle point dropped
        assert not c.non_convex
        assert c.max_dev_pct == pytest.approx(0.0, abs=1e-9)
        assert hc.curve_status(c) == "ok"

    def test_convex_reproduces_points(self) -> None:
        pts = [(50.0, 3000.0), (100.0, 2200.0), (150.0, 2000.0)]
        c = hc.build_fuel_curve(pts)
        for p, cen in pts:
            assert c.fuel(p) == pytest.approx(p * cen)
        assert c.slopes == sorted(c.slopes)
        assert len(c.slopes) == 2
        assert c.pmin == pytest.approx(50.0)

    def test_non_convex_reports_deviation(self) -> None:
        # middle point well above the chord
        pts = [(50.0, 3000.0), (100.0, 2600.0), (150.0, 2000.0)]
        c = hc.build_fuel_curve(pts)
        assert c.non_convex
        assert c.hull_points == 2
        f_hull = c.fuel(100.0)
        dev = (100.0 * 2600.0 - f_hull) / (100.0 * 2600.0)
        assert c.max_dev_pct == pytest.approx(100.0 * dev)
        assert c.max_dev_kcal_kwh == pytest.approx(2600.0 - f_hull / 100.0)
        assert hc.curve_status(c) == "non_convex"

    def test_negative_intercept_clipped(self) -> None:
        # F = 3000 P - 20000 (rising average heat rate): intercept < 0
        pts = [(p, 3000.0 - 20000.0 / p) for p in (50.0, 100.0)]
        c = hc.build_fuel_curve(pts)
        assert c.noload == 0.0
        assert c.breakpoints == pytest.approx([50.0, 100.0])
        assert c.slopes[0] == pytest.approx((3000.0 * 50.0 - 20000.0) / 50.0)
        for p, cen in pts:
            assert c.fuel(p) == pytest.approx(p * cen)

    def test_origin_mode(self) -> None:
        pts = [(50.0, 3000.0), (100.0, 2200.0), (150.0, 2000.0)]
        c = hc.build_fuel_curve(pts, no_load_mode="origin")
        assert c.noload == 0.0
        assert c.slopes == pytest.approx([2000.0])
        assert not c.non_convex
        assert c.max_dev_pct > 30.0

    def test_non_increasing(self) -> None:
        pts = [(280.0, 1900.0), (290.0, 1700.0), (300.0, 1680.0)]
        c = hc.build_fuel_curve(pts)
        assert hc.curve_status(c) == "non_increasing_fuel"

    def test_errors(self) -> None:
        with pytest.raises(ValueError, match="two distinct"):
            hc.build_fuel_curve([(50.0, 3000.0), (50.0, 2900.0)])
        with pytest.raises(ValueError, match="no_load_mode"):
            hc.build_fuel_curve([(50.0, 3000.0), (60.0, 2900.0)], no_load_mode="x")
        with pytest.raises(ValueError, match="positive"):
            hc.with_incremental([(50.0, 3000.0)], 0.0, 2500.0)

    def test_with_incremental(self) -> None:
        pts = hc.with_incremental([(100.0, 2000.0), (200.0, 1800.0)], 20.0, 2500.0)
        p, cen = pts[-1]
        assert p == pytest.approx(220.0)
        assert cen * p == pytest.approx(200.0 * 1800.0 + 20.0 * 2500.0)

    def test_heat_units(self) -> None:
        assert hc.heat_unit_factor("Mcal") == 1.0
        assert hc.heat_unit_factor("GJ") == pytest.approx(0.004184)
        assert hc.heat_unit_factor("MMBtu") == pytest.approx(1 / 252.164)
        assert hc.heat_unit_factor("m3", 9000.0) == pytest.approx(1000.0 / 9000.0)
        with pytest.raises(ValueError, match="PCS"):
            hc.heat_unit_factor("m3")


# ---------------------------------------------------------------------------
# emit
# ---------------------------------------------------------------------------


def _all_points() -> list[dict[str, str]]:
    pts: list[dict[str, Any]] = []
    for doc_id, text in ((10, LETTER_A), (5, LETTER_OLD), (11, LETTER_ODD)):
        pts += hc.parse_letter(text, _src(doc_id))[1]
    return _rows(pts)


class TestEmit:
    def test_build_curves(self) -> None:
        recs = {
            (r["cen_unit"], r["configuration"], r["fuel"]): r
            for r in hr.build_curves(_all_points())
        }
        cc = recs[("TER Ficticia F1", "CC", "gas")]
        assert cc["letter_ref"] == "DE01234-31"  # newer letter wins
        assert cc["n_points"] == 5
        assert cc["status"] in hr.CURVE_OK
        assert cc["test_pmin_mw"] == pytest.approx(100.0)
        assert cc["test_pmax_mw"] == pytest.approx(200.0)
        fa_mixed = recs[("TER Ficticia F1", "CC+FA", "gas+lpg")]
        assert fa_mixed["status"] == "mixed_fuel"
        assert fa_mixed["fa_delta_mw"] == pytest.approx(20.0)
        assert fa_mixed["test_pmax_mw"] == pytest.approx(220.0)
        assert fa_mixed["base_letter_ref"] == "DE01234-31"
        fa = recs[("Ficticia F1", "CC+FA", "gas")]
        # "Unidad Ficticia F1" == "Central TER Ficticia F1" (unit key)
        assert fa["status"] in hr.CURVE_OK
        assert fa["test_pmax_mw"] == pytest.approx(210.0)
        single = recs[("TER Ficticia F2", "unit", "diesel")]
        assert single["status"] == "single_point"

    def test_fa_on_same_unit(self) -> None:
        text = LETTER_A.replace("Unidad Ficticia F1", "Central TER Ficticia F1")
        recs = {
            (r["configuration"], r["fuel"]): r
            for r in hr.build_curves(_rows(hc.parse_letter(text, _src(1))[1]))
        }
        fa = recs[("CC+FA", "gas")]
        assert fa["status"] in hr.CURVE_OK
        assert fa["test_pmax_mw"] == pytest.approx(210.0)

    def test_fa_without_base(self) -> None:
        head = LETTER_A.split("Tabla 1:", maxsplit=1)[0]
        text = head + "Tabla 3:" + LETTER_A.split("Tabla 3:", maxsplit=1)[1]
        recs = hr.build_curves(_rows(hc.parse_letter(text, _src(1))[1]))
        assert {r["status"] for r in recs} == {"fa_without_base"}
        summary, segments, _ = hr.emit(recs)
        assert not segments
        assert {r["fuel"] for r in summary} == {"gas+lpg", "gas"}

    def test_emit_and_patch(self) -> None:
        recs = hr.build_curves(_all_points())
        name_map = {
            (hc.unit_key("TER Ficticia F1"), "CC", "gas"): "F1_CC",
            (hc.unit_key("TER Ficticia F1"), "OC", "*"): "F1_TG",
        }
        summary, segments, patch = hr.emit(recs, name_map=name_map)
        by_key = {e["key"]: e for e in patch["entries"]}
        cc = by_key["TER Ficticia F1|CC|gas"]
        assert cc["generator"] == "F1_CC"
        assert cc["heat_unit"] == "Mcal/MWh"
        assert cc["pmax_segments"][-1] == pytest.approx(200.0)
        hrs = cc["heat_rate_segments"]
        assert all(b > a for a, b in zip(hrs, hrs[1:], strict=False))
        assert cc["noload_fuel"] > 0.0
        assert by_key["TER Ficticia F1|OC|diesel"]["generator"] == "F1_TG"
        assert "pmax_segments" not in by_key["TER Ficticia F2|unit|diesel"]
        seg_cc = [s for s in segments if s["generator"] == "F1_CC"]
        assert seg_cc[0]["p_from_mw"] == pytest.approx(100.0)
        assert seg_cc[0]["noload_fuel"] == cc["noload_fuel"]
        assert seg_cc[-1]["noload_fuel"] == "" or len(seg_cc) == 1
        assert {r["status"] for r in summary} >= {"mixed_fuel", "single_point"}

    def test_emit_gj_and_pcs(self) -> None:
        recs = [r for r in hr.build_curves(_all_points()) if r["fuel"] == "gas"]
        _, _, patch_m = hr.emit(recs)
        _, _, patch_g = hr.emit(recs, heat_unit="GJ")
        _, _, patch_v = hr.emit(recs, heat_unit="m3", pcs={"gas": 9000.0})
        e_m = next(e for e in patch_m["entries"] if "noload_fuel" in e)
        e_g = next(e for e in patch_g["entries"] if e["key"] == e_m["key"])
        e_v = next(e for e in patch_v["entries"] if e["key"] == e_m["key"])
        assert e_g["noload_fuel"] == pytest.approx(
            e_m["noload_fuel"] * 0.004184, rel=1e-5
        )
        assert e_v["heat_rate_segments"][0] == pytest.approx(
            e_m["heat_rate_segments"][0] * 1000.0 / 9000.0, rel=1e-5
        )
        assert e_v["heat_unit"] == "m3/MWh"
        summary, _, _ = hr.emit(recs, heat_unit="m3")
        assert {r["status"] for r in summary if r["status"] != "fa_without_base"} == {
            "no_pcs"
        }

    def test_strict_merges_rounding_ties(self) -> None:
        assert hr._strict([1.0, 2.0, 3.0], [5.0, 5.0, 6.0]) == ([2.0, 3.0], [5.0, 6.0])

    def test_name_map(self, tmp_path: Path) -> None:
        path = tmp_path / "map.csv"
        path.write_text(
            "cen_unit,configuration,fuel,generator\nTER Ficticia F1,CC,gas,G1\n"
            "TER Ficticia F2,,,G2\n",
            encoding="utf-8",
        )
        m = hr.load_name_map(path)
        assert m[("ficticia f1", "CC", "gas")] == "G1"
        assert m[("ficticia f2", "*", "*")] == "G2"
        assert not hr.load_name_map(None)
        rec = {"unit_key": "ficticia f2", "configuration": "OC", "fuel": "x"}
        assert hr._mapped(m, rec) == "G2"
        assert hr._mapped({("ficticia f2", "*", "x"): "G3"}, rec) == "G3"
        assert hr._mapped({}, rec) is None

    def test_parse_kv(self) -> None:
        assert hr._parse_kv(["Gas=9300", "diesel = 10900"], "--pcs") == {
            "gas": 9300.0,
            "diesel": 10900.0,
        }
        assert not hr._parse_kv(None, "--pcs")
        with pytest.raises(ValueError, match="FUEL=VALUE"):
            hr._parse_kv(["gas"], "--pcs")


# ---------------------------------------------------------------------------
# apply
# ---------------------------------------------------------------------------


def _patch() -> dict[str, Any]:
    entry = {
        "pmax_segments": [150.0, 200.0],
        "heat_rate_segments": [1500.0, 1700.0],
        "noload_fuel": 90000.0,
    }
    return {
        "entries": [
            {"key": "a", "generator": "G1", "status": "ok", **entry},
            {"key": "b", "generator": "G2", "status": "non_convex", **entry},
            {"key": "c", "generator": "G3", "status": "ok", **entry},
            {"key": "d", "generator": "G4", "status": "mixed_fuel", **entry},
            {"key": "e", "generator": "GX", "status": "ok", **entry},
            {"key": "f", "generator": None, "status": "ok", **entry},
            {"key": "g", "generator": "G5", "status": "ok", **entry, "noload_fuel": 0},
        ]
    }


def _planning() -> dict[str, Any]:
    return {
        "system": {
            "generator_array": [
                {"uid": 1, "name": "G1", "heat_rate": 1600.0},
                {"uid": 2, "name": "G2"},
                {"uid": 3, "name": "G3"},
                {"uid": 4, "name": "G4"},
                {"uid": 5, "name": "G5"},
            ],
            "commitment_array": [
                {"uid": 1, "name": "uc1", "generator": "G1", "noload_cost": 10.0},
                {"uid": 2, "name": "uc2", "generator": 2},
            ],
        }
    }


class TestApply:
    def test_apply(self) -> None:
        planning = _planning()
        warnings = hr.apply_patch(planning, _patch())
        gens = {g["name"]: g for g in planning["system"]["generator_array"]}
        assert "heat_rate" not in gens["G1"]
        assert gens["G1"]["heat_rate_segments"] == [1500.0, 1700.0]
        assert gens["G2"]["pmax_segments"] == [150.0, 200.0]
        assert "pmax_segments" not in gens["G4"]
        assert gens["G5"]["pmax_segments"] == [150.0, 200.0]
        cmts = planning["system"]["commitment_array"]
        assert cmts[0]["noload_fuel"] == 90000.0
        assert cmts[1]["noload_fuel"] == 90000.0
        text = "\n".join(warnings)
        assert "uc" not in text
        assert "G2: Commitment.noload_cost is unset" in text
        assert "G3: no Commitment" in text
        assert "d: status mixed_fuel" in text
        assert "GX' not in the case" in text

    def test_strict_convex_and_duplicates(self) -> None:
        planning = _planning()
        hr.apply_patch(planning, _patch(), allow_non_convex=False)
        gens = {g["name"]: g for g in planning["system"]["generator_array"]}
        assert "pmax_segments" not in gens["G2"]
        dup = {"entries": [_patch()["entries"][0]] * 2}
        with pytest.raises(ValueError, match="more than one"):
            hr.apply_patch(_planning(), dup)


# ---------------------------------------------------------------------------
# fetch (network mocked)
# ---------------------------------------------------------------------------

API = hf.INFOTECNICA_API


def _ficha(ref: str | None) -> dict[str, Any]:
    rows: dict[str, Any] = {
        "a": "not a row",
        "b": {"nombre_concepto": "11.1.2 Subestación", "valor_texto": "S/E X"},
    }
    if ref is not None:
        rows["c"] = {
            "nombre_concepto": "11.1.41 Curva de consumo especifico de las unidades",
            "valor_texto": ref,
            "estado_certificacion_nombre": "Validado",
            "fecha_modificacion": "2031-03-12T00:00:00",
        }
    return rows


def _fake_api(tmp_path: Path) -> tuple[dict[str, bytes], list[str]]:
    zip_path = tmp_path / "bundle.zip"
    with zipfile.ZipFile(zip_path, "w") as zf:
        zf.writestr("DE07777-30.pdf", LETTER_A.encode())
        zf.writestr("Informe-Final.pdf", LETTER_REPORT.encode())
        zf.writestr("sub/", b"")
        zf.writestr("notes.txt", b"x")
    units = [
        {"id": 1, "nombre": "TER FICTICIA F1-TG", "central_nombre": "TER FICTICIA",
         "tipo_tecnologia_nombre": "Termoeléctrica CC"},
        {"id": 2, "nombre": "TER FICTICIA F1-TV", "central_nombre": "TER FICTICIA",
         "tipo_tecnologia_nombre": "Termoeléctrica CC"},
        {"id": 3, "nombre": "PFV SOL", "central_nombre": "PFV SOL",
         "tipo_tecnologia_nombre": "Fotovoltaica"},
        {"id": 4, "nombre": "TER OTRA U1", "central_nombre": "TER OTRA",
         "tipo_tecnologia_nombre": "Termoeléctrica TG"},
        {"id": 5, "nombre": "TER ZIP U1", "central_nombre": "TER ZIP",
         "tipo_tecnologia_nombre": "Termoeléctrica TG"},
    ]  # fmt: skip
    doc_a = {"id": 100, "nombre": "DE 01234-31", "extension": ".pdf", "filesize": 120.0,
             "fecha_modificacion": "2031-03-12"}  # fmt: skip
    doc_old = {"id": 90, "nombre": "DE00777-29-Establecimiento", "extension": ".pdf",
               "filesize": 120.0, "fecha_modificacion": "2029-01-06"}  # fmt: skip
    docs_1 = [
        doc_a,
        doc_old,
        {"id": 91, "nombre": "Informe Final Consumo Especifico", "extension": ".pdf",
         "filesize": 120.0, "fecha_modificacion": "2030-01-01"},
        {"id": 92, "nombre": "Diagrama unilineal", "extension": ".pdf",
         "filesize": 12.0, "fecha_modificacion": "2030-01-01"},
        {"id": 93, "nombre": "Carta aceptación CEN", "extension": ".dwg",
         "filesize": 12.0, "fecha_modificacion": "2030-01-01"},
        {"id": 94, "nombre": "Curva CEN enorme", "extension": ".pdf",
         "filesize": 90000.0, "fecha_modificacion": "2030-01-01"},
        {"id": 95, "nombre": "DE 05555-30 caída", "extension": ".pdf",
         "filesize": 1.0, "fecha_modificacion": "2030-01-01"},
    ]  # fmt: skip
    docs_5 = [{"id": 200, "nombre": "Ficticia - Curva CEN", "extension": ".zip",
               "filesize": 10.0, "fecha_modificacion": "2030-05-05"}]  # fmt: skip
    body = {
        f"{API}/unidades-generadoras/": json.dumps({"results": units}).encode(),
        f"{API}/unidades-generadoras/1/fichas-tecnicas/general/": json.dumps(
            _ficha("DE01234-31")
        ).encode(),
        f"{API}/unidades-generadoras/2/fichas-tecnicas/general/": json.dumps(
            list(_ficha("DE01234-31").values())
        ).encode(),
        f"{API}/unidades-generadoras/4/fichas-tecnicas/general/": json.dumps(
            _ficha(None)
        ).encode(),
        f"{API}/unidades-generadoras/5/fichas-tecnicas/general/": json.dumps(
            _ficha("Ficticia - Curva CEN.zip")
        ).encode(),
        f"{API}/unidades-generadoras/1/documentos/": json.dumps(docs_1).encode(),
        f"{API}/unidades-generadoras/2/documentos/": json.dumps([doc_a]).encode(),
        f"{API}/unidades-generadoras/4/documentos/": b"[]",
        f"{API}/unidades-generadoras/5/documentos/": json.dumps(docs_5).encode(),
        f"{API}/unidades-generadoras/1/documentos/100/": LETTER_A.encode(),
        f"{API}/unidades-generadoras/2/documentos/100/": LETTER_A.encode(),
        f"{API}/unidades-generadoras/1/documentos/90/": LETTER_OLD.encode(),
        f"{API}/unidades-generadoras/5/documentos/200/": zip_path.read_bytes(),
    }
    calls: list[str] = []
    return body, calls


def _getter(body: dict[str, bytes], calls: list[str]):
    def get(url: str) -> bytes:
        calls.append(url)
        if url not in body:
            raise urllib.error.HTTPError(url, 404, "not found", Message(), None)
        return body[url]

    return get


class TestFetch:
    def test_candidates(self) -> None:
        assert hf.is_candidate_doc("DE 06230-22")
        assert hf.is_candidate_doc("Carta Aceptación CEN")
        assert not hf.is_candidate_doc("Informe Prueba Consumo Específico")
        assert not hf.is_candidate_doc("Planos generales")
        assert hf.is_candidate_doc("Informe X DE01234-31", "DE 01234-31")
        assert hf.is_candidate_doc(
            "Ficticia_-_Curva_CEN", "Anexo (Ficticia - Curva CEN.zip)"
        )
        assert not hf.matches_field_ref("otro", "PENDIENTE")
        assert not hf.matches_field_ref("x", None)
        assert not hf.matches_field_ref("abc", "ab.pdf")

    def test_cen_curve_field(self) -> None:
        assert hf.cen_curve_field(_ficha("DE01234-31"))["valor_texto"] == "DE01234-31"
        assert hf.cen_curve_field(_ficha(None)) is None
        assert hf.cen_curve_field(None) is None

    def test_select_units(self) -> None:
        units = [
            {"nombre": "TER A U1", "central_nombre": "TER A",
             "tipo_tecnologia_nombre": "Termoeléctrica TG"},
            {"nombre": "PFV B", "central_nombre": "PFV B",
             "tipo_tecnologia_nombre": "Fotovoltaica"},
            {"nombre": "COGEN C", "central_nombre": "C",
             "tipo_tecnologia_nombre": "Cogeneración - TG"},
        ]  # fmt: skip
        assert len(hf.select_units(units)) == 2
        assert len(hf.select_units(units, tech_regex=None)) == 3
        assert [u["nombre"] for u in hf.select_units(units, name_regex="a u")] == [
            "TER A U1"
        ]
        assert not hf.select_units(units, central_regex="zz")

    def test_fetch_parse_emit_cli(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys
    ) -> None:
        body, calls = _fake_api(tmp_path)
        cache = tmp_path / "cache"
        parser = hr.build_parser()
        args = parser.parse_args(
            ["fetch", "--cache", str(cache), "--central", "ficticia|otra|zip"]
        )
        args.http_get = _getter(body, calls)
        args.pause = 0.0
        monkeypatch.setattr("time.sleep", lambda _s: None)
        assert hr.cmd_fetch(args) == 0
        manifest = json.loads((cache / hr.MANIFEST).read_text(encoding="utf-8"))
        units = {u["unit_id"]: u for u in manifest["units"]}
        assert set(units) == {1, 2, 4, 5}
        docs1 = {d["doc_id"]: d for d in units[1]["docs"]}
        assert set(docs1) == {100, 90, 93, 94, 95}
        assert docs1[100]["is_field_ref"] is True
        assert "skipped" in docs1[93]  # .dwg
        assert "larger than" in docs1[94]["skipped"]
        assert "download failed" in docs1[95]["skipped"]
        assert units[4]["field_11_1_41"] is None
        assert units[5]["docs"][0]["is_field_ref"] is True
        # cached: a second fetch makes no unit/document request
        n_calls = len(calls)
        assert hr.cmd_fetch(args) == 0
        assert len(calls) == n_calls + 1  # only the failing doc 95 again
        capsys.readouterr()

        # parse with a fake text extractor (fixture "PDFs" are text)
        out = tmp_path / "out"
        pargs = parser.parse_args(["parse", "--cache", str(cache), "--out", str(out)])
        pargs.pdf_text = lambda data: data.decode()
        assert hr.cmd_parse(pargs) == 0
        docs = hr._read_csv(out / "cen_docs.csv")
        assert {d["status"] for d in docs} == {"ok"}
        # doc 100 shared by units 1 and 2 is parsed once
        d100 = [d for d in docs if d["doc_id"] == "100"]
        assert len(d100) == 1
        assert d100[0]["api_unit_ids"] == "1 2"
        assert any(d["zip_member"] == "DE07777-30.pdf" for d in docs)
        urows = hr._read_csv(out / "cen_units.csv")
        assert {r["unit_id"]: r["field_ref_attached"] for r in urows}["1"] == "True"
        ustat = {r["unit_id"]: r["status"] for r in urows}
        assert ustat == {"1": "ok", "2": "ok", "4": "no_letter", "5": "ok"}

        # emit + apply through the top-level CLI
        name_map = tmp_path / "map.csv"
        name_map.write_text(
            "cen_unit,configuration,fuel,generator\nTER Ficticia F1,CC,gas,G1\n",
            encoding="utf-8",
        )
        assert (
            cli(["heat-rate", "emit", "--out", str(out), "--name-map", str(name_map)])
            == 0
        )
        summary = hr._read_csv(out / "heat_rate_summary.csv")
        assert any(r["generator"] == "G1" for r in summary)
        patch = json.loads((out / "heat_rate_patch.json").read_text(encoding="utf-8"))
        g1 = next(e for e in patch["entries"] if e["generator"] == "G1")
        # same letter in doc 100 and in the zip (doc 200): latest doc id wins
        assert g1["letter_ref"] == "DE01234-31"
        assert g1["doc_id"] == "200"
        case = tmp_path / "case.json"
        case.write_text(json.dumps(_planning()), encoding="utf-8")
        new = tmp_path / "new.json"
        assert (
            cli(["heat-rate", "apply", "--patch", str(out / "heat_rate_patch.json"),
                 "--case", str(case), "--output", str(new)])
            == 0
        )  # fmt: skip
        planning = json.loads(new.read_text(encoding="utf-8"))
        g = planning["system"]["generator_array"][0]
        assert g["heat_rate_segments"] == g1["heat_rate_segments"]
        assert "emit:" in capsys.readouterr().out

    def test_fetch_no_units(self, tmp_path: Path) -> None:
        body, calls = _fake_api(tmp_path)
        args = hr.build_parser().parse_args(
            ["fetch", "--cache", str(tmp_path / "c"), "--name", "nada"]
        )
        args.http_get = _getter(body, calls)
        assert hr.cmd_fetch(args) == 3

    def test_http_get(self, monkeypatch: pytest.MonkeyPatch) -> None:
        seen: dict[str, Any] = {}

        class Resp:
            def __enter__(self) -> Any:
                return self

            def __exit__(self, *_a: object) -> None:
                return None

            def read(self) -> bytes:
                return b"{}"

        def fake_urlopen(req: Any, timeout: float) -> Any:
            seen["ua"] = req.get_header("User-agent")
            seen["timeout"] = timeout
            return Resp()

        monkeypatch.setattr(hf.urllib.request, "urlopen", fake_urlopen)
        assert hf.http_get("https://example.invalid/x") == b"{}"
        assert seen["ua"] == hf.USER_AGENT
        assert "@" not in hf.USER_AGENT

    def test_pdf_members(self, tmp_path: Path) -> None:
        path = tmp_path / "z.zip"
        with zipfile.ZipFile(path, "w") as zf:
            zf.writestr("a.pdf", b"x" * 10)
            zf.writestr("b.pdf", b"y" * 2000)
            zf.writestr("Informe.pdf", b"z")
        members = hf.pdf_members(path, max_member_mb=1000 / 1024 / 1024)
        assert members == [("a.pdf", b"x" * 10)]


# ---------------------------------------------------------------------------
# parse edge cases, pdftotext, CLI
# ---------------------------------------------------------------------------


class TestParseEdges:
    def _manifest(self, tmp_path: Path, files: dict[str, bytes]) -> dict[str, Any]:
        docs = []
        for i, (name, data) in enumerate(files.items()):
            p = tmp_path / name
            p.write_bytes(data)
            docs.append({"doc_id": i, "doc_name": name, "path": str(p)})
        return {
            "units": [
                {"unit_id": 7, "unit": "U7", "central": "C", "docs": docs},
                {"unit_id": 8, "unit": "U8", "central": "C", "docs": [],
                 "field_11_1_41": {"valor_texto": "PENDIENTE"}},
                {"unit_id": 9, "unit": "U9", "central": "C",
                 "docs": [{"doc_id": 1, "doc_name": "x", "skipped": "size"}]},
            ]
        }  # fmt: skip

    def test_statuses(self, tmp_path: Path) -> None:
        empty_zip = tmp_path / "e.zip"
        with zipfile.ZipFile(empty_zip, "w") as zf:
            zf.writestr("readme.txt", b"x")
        manifest = self._manifest(
            tmp_path,
            {
                "scan.pdf": b"   ",
                "bad.zip": b"not a zip",
                "empty.zip": empty_zip.read_bytes(),
            },
        )
        _, _, docs, units = hr.parse_manifest(manifest, pdf_text=lambda d: d.decode())
        st = {d["doc_name"]: d["status"] for d in docs}
        assert st["scan.pdf"] == "no_text_needs_ocr"
        assert st["bad.zip"].startswith("error")
        assert st["empty.zip"] == "zip_without_letter"
        ustat = {u["unit_id"]: u["status"] for u in units}
        assert ustat[7] == "needs_ocr_or_manual"
        assert ustat[8] == "no_letter (11.1.41=PENDIENTE)"
        assert ustat[9] == "not_downloaded"

    def test_report_only(self, tmp_path: Path) -> None:
        manifest = self._manifest(tmp_path, {"r.pdf": LETTER_REPORT.encode()})
        _, _, _, units = hr.parse_manifest(manifest, pdf_text=lambda d: d.decode())
        assert units[0]["status"] == "no_cen_table_manual"

    def test_pdftotext(self, monkeypatch: pytest.MonkeyPatch) -> None:
        monkeypatch.setattr(hr.shutil, "which", lambda _n: None)
        with pytest.raises(RuntimeError, match="pdftotext"):
            hr.pdf_bytes_to_text(b"%PDF")
        monkeypatch.setattr(hr.shutil, "which", lambda _n: "/bin/pdftotext")

        def fake_run(cmd: list[str], **_kw: Any) -> subprocess.CompletedProcess[bytes]:
            assert Path(cmd[2]).read_bytes() == b"%PDF"
            return subprocess.CompletedProcess(cmd, 0, stdout="texto".encode())

        monkeypatch.setattr(hr.subprocess, "run", fake_run)
        assert hr.pdf_bytes_to_text(b"%PDF") == "texto"

    def test_emit_cli_errors(self, tmp_path: Path) -> None:
        out = tmp_path / "o"
        out.mkdir()
        hr._write_csv(out / "cen_points.csv", _all_points(), hr.POINT_COLUMNS)
        assert hr.main(["emit", "--out", str(out), "--pcs", "gas"]) == 3
        assert hr.main(["-v", "emit", "--out", str(out), "--heat-unit", "GJ"]) == 0

    def test_apply_cli_error(self, tmp_path: Path) -> None:
        patch = tmp_path / "p.json"
        patch.write_text(json.dumps({"entries": [_patch()["entries"][0]] * 2}))
        case = tmp_path / "c.json"
        case.write_text(json.dumps(_planning()))
        assert (
            hr.main(["apply", "--patch", str(patch), "--case", str(case),
                     "--output", str(tmp_path / "n.json"), "--strict-convex"])
            == 3
        )  # fmt: skip

    def test_pause_floor(self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
        seen: dict[str, float] = {}

        def fake_fetch(args: Any) -> int:
            seen["pause"] = args.pause
            return 0

        monkeypatch.setattr(hr, "cmd_fetch", fake_fetch)
        parser = hr.build_parser()
        monkeypatch.setattr(hr, "build_parser", lambda: parser)
        for action in parser._subparsers._group_actions[0].choices.values():  # type: ignore[union-attr]
            if action.prog.endswith("fetch"):
                action.set_defaults(func=fake_fetch)
        assert hr.main(["fetch", "--cache", str(tmp_path), "--pause", "0.5"]) == 0
        assert seen["pause"] == 2.0


@pytest.mark.parametrize("mode", ["auto", "always", "never"])
def test_write_csv_compress_csv_round_trip(tmp_path: Path, mode: str) -> None:
    """--compress-csv: tables follow the size rule and read back the same."""
    rows = [{"a": str(i), "b": "x" * 40} for i in range(200)]  # > 4 KiB
    small = [{"a": "1", "b": "y"}]
    case_csv.configure(mode)
    assert hr._write_csv(tmp_path / "big.csv", rows, ["a", "b"]) == 200
    assert hr._write_csv(tmp_path / "small.csv", small, ["a", "b"]) == 1
    big_zst = (tmp_path / "big.csv.zst").exists()
    small_zst = (tmp_path / "small.csv.zst").exists()
    assert big_zst == (mode != "never")
    assert small_zst == (mode == "always")
    assert hr._read_csv(tmp_path / "big.csv") == rows
    assert hr._read_csv(tmp_path / "small.csv") == small


def test_cli_compress_csv_option() -> None:
    args = hr.build_parser().parse_args(
        ["--compress-csv", "never", "parse", "--cache", "c", "--out", "o"]
    )
    assert args.compress_csv == "never"
