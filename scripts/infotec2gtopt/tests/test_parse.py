# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Free-text value parsers."""

from __future__ import annotations

from datetime import date

import pytest

from infotec2gtopt._parse import (
    MISSING,
    Ficha,
    Spec,
    TapRange,
    Value,
    clock_to_phase_shift_deg,
    kv_from_name,
    kv_pair_from_name,
    mva_from_name,
    mvar_from_name,
    norm,
    norm_words,
    parse_date,
    parse_number,
    parse_quantity,
    parse_tap_position,
    parse_tap_range,
    tap_range_from_steps,
    vector_group_clocks,
)


@pytest.mark.parametrize(
    ("text", "want"),
    [
        ("0,0349", 0.0349),
        ("13.8", 13.8),
        ("1.234,5", 1234.5),
        ("1,234.5", 1234.5),
        ("1.234.567", 1234567.0),
        ("1,234,567", 1234567.0),
        ("285472,771892517", 285472.771892517),
        ("  -2,5 kV", -2.5),
        ("13.8-24(13.8kV en servicio)", 13.8),
        ("24/13,2 (13,2 kV en servicio)", 13.2),
        (7, 7.0),
        (2.5, 2.5),
        (float("nan"), None),
        (True, None),
        (None, None),
        ("", None),
        ("NO APLICA", None),
        ("Sin información", None),
        ("En anexo", None),
        ("---", None),
        ("abc", None),
        ("+", None),
        ("1.2.3,4,5", None),
    ],
)
def test_parse_number(text: object, want: float | None) -> None:
    got = parse_number(text)
    assert got == (pytest.approx(want) if want is not None else None)


def test_parse_quantity_units() -> None:
    assert parse_quantity("1935 A", "kA") == pytest.approx(1.935)
    assert parse_quantity("1,9 kA", "kA") == pytest.approx(1.9)
    assert parse_quantity("75.9kV", "kV") == pytest.approx(75.9)
    assert parse_quantity("230000 V", "kV") == pytest.approx(230.0)
    assert parse_quantity("500 kVAr", "MVAr") == pytest.approx(0.5)
    assert parse_quantity("12", "kA") == 12.0  # no unit in the text
    assert parse_quantity("12 MW", "kA") == 12.0  # other dimension: kept
    assert parse_quantity("12 A", "furlong") == 12.0  # unknown wanted unit
    assert parse_quantity(3.0, "kA") == 3.0
    assert parse_quantity(None, "kA") is None


def test_names() -> None:
    assert kv_from_name("BA S/E CENTRAL ALFALFAL 12KV BP1") == 12.0
    assert kv_from_name("CER 13,2 kV") == pytest.approx(13.2)
    assert kv_from_name("SIN TENSION") is None
    assert kv_pair_from_name("PLANTA ARAUCO 69/13.8KV 40MVA 1") == (69.0, 13.8)
    assert kv_pair_from_name("MEDELLIN 220/23/13,8KV") == (220.0, 23.0, 13.8)
    assert not kv_pair_from_name("NO PAIR")
    assert mva_from_name("X 69/13.8KV 40MVA 1") == 40.0
    assert mva_from_name("RE 91MVAR") is None
    assert mvar_from_name("RE S/E ALTO JAHUEL JZ3 242KV 91MVAR") == 91.0
    assert mvar_from_name(None) is None
    assert norm("S/E Colbún 220") == "secolbun220"
    assert norm_words("2.8 Impedancia  Tap-central") == "2 8 impedancia tap central"


@pytest.mark.parametrize(
    ("text", "want"),
    [
        ("69±8x1,65%", TapRange(8, 8, 1.65, 69.0)),
        ("+/-10x1%", TapRange(10, 10, 1.0)),
        ("220 ± 10 x 1 %", TapRange(10, 10, 1.0, 220.0)),
        ("+5x2,5%/-7x2,5%", TapRange(7, 5, 2.5)),
        ("110 +8x1.25% -8x1.25%", TapRange(8, 8, 1.25, 110.0)),
        ("sin cambiador", None),
        (None, None),
    ],
)
def test_parse_tap_range(text: str | None, want: TapRange | None) -> None:
    assert parse_tap_range(text) == want


def test_tap_range_properties() -> None:
    r = TapRange(8, 8, 1.25)
    assert r.steps == 17
    assert r.ratio_min == pytest.approx(0.9)
    assert r.ratio_max == pytest.approx(1.1)


def test_tap_range_from_steps() -> None:
    assert tap_range_from_steps("17", "1,25") == TapRange(8, 8, 1.25)
    assert tap_range_from_steps("18", "1") == TapRange(8, 9, 1.0)
    assert tap_range_from_steps("1", "1") is None
    assert tap_range_from_steps("17", "NO APLICA") is None
    assert tap_range_from_steps("17", "25") is None


def test_tap_position() -> None:
    assert parse_tap_position("1 (75.9kV)") == (1, 75.9)
    assert parse_tap_position("9") == (9, None)
    assert parse_tap_position("(69kV)") == (None, 69.0)
    assert parse_tap_position(None) == (None, None)


def test_vector_groups() -> None:
    assert vector_group_clocks("YNd1") == [1]
    assert vector_group_clocks("YNyn0d1") == [0, 1]
    assert vector_group_clocks("Dyn11") == [11]
    assert vector_group_clocks("YNa0d11") == [0, 11]
    assert vector_group_clocks("NO APLICA") == []
    assert vector_group_clocks(None) == []
    assert clock_to_phase_shift_deg(1) == 30.0
    assert clock_to_phase_shift_deg(11) == -30.0
    assert clock_to_phase_shift_deg(6) == 180.0
    assert clock_to_phase_shift_deg(0) == 0.0


@pytest.mark.parametrize(
    ("text", "want"),
    [
        ("1997", date(1997, 1, 1)),
        ("31-12-1979 0:00:00", date(1979, 12, 31)),
        ("2022-12-05T10:40:40", date(2022, 12, 5)),
        ("12/2015", date(2015, 12, 1)),
        ("31-02-2020", None),
        ("2020-02-31", None),
        ("NO APLICA", None),
        ("", None),
        ("sin fecha", None),
        (2001, date(2001, 1, 1)),
        (5, None),
        (None, None),
    ],
)
def test_parse_date(text: object, want: date | None) -> None:
    assert parse_date(text) == want


def test_ficha_lookup() -> None:
    raw = {
        "row_header_11": {"nombre_concepto": None},
        "a": {
            "id_concepto": 46,
            "nombre_concepto": "2.7 Tensión nominal AT (f-f) del equipo",
            "valor_texto": "",
            "valor_numerico": 69.0,
            "estado_certificacion_nombre": "Validado",
            "unidad_nemo": "[kV]",
        },
        "b": {
            "id_concepto": None,
            "nombre_concepto": "Límite térmico",
            "valor_texto": "1935 A",
            "estado_certificacion_nombre": "Rechazado",
        },
        "c": "not a row",
    }
    f = Ficha(raw)
    assert len(f) == 2
    assert f.value(Spec((46,))) == Value(69.0, "Validado", "ficha", 69.0)
    v = f.value(Spec((), (r"limite termico",)), unit="kA")
    assert v.value == pytest.approx(1.935)
    assert v.status == "Rechazado"
    assert f.value(Spec((), (r"limite",), (r"termico",))) is MISSING
    assert f.text(Spec((999,))) is None
    assert f.text(Spec((46,))) == 69.0
    assert not f.value(Spec((), ("nothing",))).ok
    assert len(Ficha(None)) == 0
    assert len(Ficha([raw["a"]])) == 1
