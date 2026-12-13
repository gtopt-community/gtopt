# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Inertia overlay from cached Infotécnica sheets and literature values."""

from __future__ import annotations

import csv
import io
import json
import math
import runpy
import sys
from pathlib import Path

import pytest

from gtopt_shared.infotecnica import cache_key
from pf2gtopt import inertia as inr


def _row(cid: int, num: float | None, txt: str | None = None) -> dict:
    return {
        "id_concepto": cid,
        "nombre_concepto": f"c{cid}",
        "valor_numerico": num,
        "valor_texto": txt,
    }


def _put(cache: Path, path: str, data: object) -> None:
    f = cache / cache_key(path)
    f.parent.mkdir(parents=True, exist_ok=True)
    f.write_text(json.dumps(data), encoding="utf-8")


def _cache(tmp_path: Path) -> Path:
    c = tmp_path / "cache"
    units = [
        (1, "HP Uno U1", "Hidroeléctrica de Pasada"),
        (2, "HP DOS U1", "Hidroeléctrica de Embalse"),
        (3, "TER TRES", "Termoeléctrica TV"),
        (4, "TER CUATRO", "Motor de Combustión Interna"),
        (5, "HP CINCO", "Hidroeléctrica de Pasada"),
        (6, "HP SEIS", "Minihidro de pasada"),
    ]
    _put(
        c,
        "/unidades-generadoras/",
        {
            "results": [
                {"id": i, "nombre": n, "tipo_tecnologia_nombre": t} for i, n, t in units
            ]
        },
    )
    gen = {
        1: [_row(inr.H_TG, None, "3,5")],
        2: [_row(inr.J_GEN, 10970.04), _row(inr.RPM, None, "600")],
        3: [_row(inr.J_GEN, 11000.0), _row(inr.RPM, 3000.0)],
        5: [_row(inr.J_GEN, 150000.0), _row(inr.RPM, 500.0)],
        6: [_row(inr.J_GEN, None, "n/a"), {"bad": 1}, _row(inr.RPM, 0.0)],
    }
    gral = {
        2: {"a": _row(inr.S_MAX, None, "8,02")},
        3: {"a": _row(inr.S_MAX, 330.0), "b": _row(inr.P_GROSS, 310.0)},
        5: {"a": _row(inr.S_MAX, 23.61)},
    }
    for i, rows in gen.items():
        _put(c, f"/unidades-generadoras/{i}/fichas-tecnicas/generadores/", rows)
    for i, rows in gral.items():
        _put(c, f"/unidades-generadoras/{i}/fichas-tecnicas/general/", rows)
    return c


def test_number_and_h_from_j() -> None:
    assert inr.number("8,02") == pytest.approx(8.02)
    assert inr.number("1.234,5") == pytest.approx(1234.5)
    assert inr.number("330.0") == pytest.approx(330.0)
    assert inr.number(7) == pytest.approx(7.0)
    assert inr.number("No Aplica") is None
    assert inr.number(0.0) is None
    assert inr.number(math.inf) is None
    # Chacabuquito: 10970 kg m2, 600 rpm, 8.02 MVA -> 2.70 s
    assert inr.h_from_j(10970.04, 600.0, 8.02) == pytest.approx(2.7, abs=0.01)


def test_rows_by_preference(tmp_path: Path) -> None:
    units = inr.load_units(_cache(tmp_path))
    names = [
        "HP UNO U1",  # sheet H
        "HP DOS U1",  # hydro J
        "TER TRES",  # thermal: typical, J quoted
        "TER CUATRO",  # engine: left
        "HP CINCO",  # J outside 1-6 s, flagged
        "HP SEIS",  # no usable J: typical hydro
        "HE SIETE U1",  # no match, hydro prefix
        "TER OCHO",  # no match, thermal unknown: left
    ]
    rows, left = inr.build_rows(names, units)
    by = {r["name"]: r for r in rows}
    assert left == ["TER CUATRO", "TER OCHO"]
    assert by["HP UNO U1"]["h"] == "3.5"
    assert by["HP UNO U1"]["source"].startswith("infotecnica_h")
    assert "unidades-generadoras/1/" in by["HP UNO U1"]["source"]
    assert float(by["HP DOS U1"]["h"]) == pytest.approx(2.7, abs=0.01)
    assert by["HP DOS U1"]["source"].startswith("infotecnica_j: generator")
    assert by["TER TRES"]["h"] == "4"
    assert "generator-only J gives 1.64 s" in by["TER TRES"]["source"]
    assert "outside 1-6 s" in by["HP CINCO"]["source"]
    assert by["HP SEIS"]["h"] == "3" and by["HE SIETE U1"]["h"] == "3"
    assert by["HE SIETE U1"]["source"].startswith("typical: hydraulic")
    text = inr.to_csv(rows)
    assert list(csv.DictReader(io.StringIO(text)))[0]["name"] == "HP UNO U1"


def test_empty_cache(tmp_path: Path) -> None:
    assert not inr.load_units(tmp_path)
    _put(tmp_path, "/unidades-generadoras/", [{"id": 9, "nombre": None}])
    assert inr.load_units(tmp_path)[""].tech == ""


def test_cli(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = _cache(tmp_path)
    dyn = tmp_path / "x.dyn.json"
    dyn.write_text(
        json.dumps(
            {
                "unmapped_array": [
                    {"reason": "incomplete: h not exported", "units": ["HP UNO U1"]},
                    {"reason": "no model", "units": ["HP DOS U1"]},
                    {"reason": "incomplete: h not exported"},
                ]
            }
        ),
        encoding="utf-8",
    )
    out = tmp_path / "h.csv"
    args = ["--cache-dir", str(cache), "--dyn", str(dyn), "-o", str(out)]
    assert inr.main(args) == 0
    summ = json.loads(capsys.readouterr().out)
    assert summ == {"machines": 1, "rows": {"infotecnica_h": 1}, "left": []}
    assert "HP UNO U1" in out.read_text(encoding="utf-8")
    monkeypatch.setattr(sys, "argv", ["pf2gtopt.inertia", *args])
    monkeypatch.delitem(sys.modules, "pf2gtopt.inertia")
    with pytest.raises(SystemExit) as ex:
        runpy.run_module("pf2gtopt.inertia", run_name="__main__")
    assert ex.value.code == 0


def test_turbine_out(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """--turbine-out: the sheet's maximum gross power of every machine
    (exported records and those without H)."""
    cache = _cache(tmp_path)
    dyn = tmp_path / "x.dyn.json"
    dyn.write_text(
        json.dumps(
            {
                "gensal_array": [{"uid": 1, "name": "TER TRES"}],
                "unmapped_array": [
                    {"reason": "incomplete: h not exported", "units": ["HP UNO U1"]}
                ],
            }
        ),
        encoding="utf-8",
    )
    tur = tmp_path / "t.csv"
    args = ["--cache-dir", str(cache), "--dyn", str(dyn), "-o", str(tmp_path / "h.csv")]
    assert inr.main([*args, "--turbine-out", str(tur)]) == 0
    capsys.readouterr()
    rows = list(csv.DictReader(io.StringIO(tur.read_text(encoding="utf-8"))))
    assert [(r["name"], r["p_max_mw"]) for r in rows] == [("TER TRES", "310")]
    assert "concept 311" in rows[0]["source"]
