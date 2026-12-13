# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--line-data`` and its Infotécnica proposal helper."""

from __future__ import annotations

import json
import runpy
import sys
from dataclasses import replace
from pathlib import Path

import pytest

from gtopt_shared.infotecnica import cache_key
from pf2gtopt import line_data as ld
from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.network import ConvertOptions, extract_network, read_line_data
from pf2gtopt.tests.dgs_builder import DgsBuilder


def _case() -> DgsBuilder:
    b = DgsBuilder()
    b.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "uknom(r)"],
        [1, "A", 220],
        [2, "B", 220],
    )
    b.add(
        "ElmLne",
        ["ID(a:40)", "loc_name(a:40)", "dline(r)"],
        [5, "Alto - Bajo 220 kV C1", 10],
        [6, "Alto - Bajo 220 kV C2", 10],
        [7, "Colector Eq PH-11", 2],
    )
    b.add("ElmXnet", ["ID(a:40)", "loc_name(a:40)"], [9, "x"])
    for lid in (5, 6, 7):
        b.connect(lid, 0, 1).connect(lid, 1, 2)
    b.connect(9, 0, 1)
    return b


def _put(cache: Path, path: str, data: object) -> None:
    f = cache / cache_key(path)
    f.parent.mkdir(parents=True, exist_ok=True)
    f.write_text(json.dumps(data), encoding="utf-8")


def _row(cid: int, txt: str) -> dict:
    return {"id_concepto": cid, "valor_numerico": None, "valor_texto": txt}


def _cache(tmp_path: Path) -> Path:
    c = tmp_path / "cache"
    secs = [
        {
            "id": 11,
            "nombre": "BAJO - ALTO 220KV C1",
            "circuito": "C1",
            "tension_nominal": 220.0,
        },
        {
            "id": 12,
            "nombre": "BAJO - ALTO 220KV C2",
            "circuito": "C2",
            "tension_nominal": 220.0,
        },
        {
            "id": 13,
            "nombre": "BAJO - ALTO 220KV C2",
            "circuito": "C2",
            "tension_nominal": 220.0,
        },
        {"id": 14, "nombre": "BAJO - ALTO 66KV C1", "tension_nominal": 66.0},
        {"id": 15, "nombre": "sin tension", "tension_nominal": None},
    ]
    _put(c, "/secciones-tramos/extended/", {"results": secs})
    _put(
        c,
        "/secciones-tramos/11/fichas-tecnicas/general/",
        {
            "a": _row(ld.R_KM, "0,05"),
            "b": _row(ld.X_KM, "0,4"),
            "c": _row(ld.B_KM, "2,9"),
            "d": _row(ld.I_SUMMER, "1,2"),
            "e": _row(ld.LENGTH, "10"),
            "f": {"x": 1},
            "g": _row(999, "No Aplica"),
        },
    )
    # 12: no X -> the next candidate (13) is used
    _put(c, "/secciones-tramos/12/fichas-tecnicas/general/", [_row(ld.R_KM, "1")])
    _put(c, "/secciones-tramos/13/fichas-tecnicas/general/", [_row(ld.X_KM, "0.5")])
    return c


def test_words_and_circuit() -> None:
    assert ld.words("Est. 162 – O'Higgins 220kV C1") == {"162", "o", "higgins"}
    assert ld.circuit("X - Y 220 kV C2") == 2
    assert ld.circuit("Charrúa - Los Guindos II 220 kV") == 2
    assert ld.circuit("Patio de Mufas") is None
    assert not ld.best_match("C1 220 kV", 220.0, [], 0.07)


def test_propose_and_apply(tmp_path: Path) -> None:
    cache = _cache(tmp_path)
    dgs = parse_dgs_text(_case().render())
    net = extract_network(dgs, ConvertOptions(missing_impedance="tie"))
    net.branches.append(replace(net.branches[0], note="TypLne"))  # has data
    rows, left = ld.propose(net, dgs, cache)
    by = {r["line"]: r for r in rows}
    assert left == ["Colector Eq PH-11"]
    c1 = by["Alto - Bajo 220 kV C1"]
    assert (c1["name"], c1["x_ohm_km"], c1["i_ka"]) == ("5", "0.4", "1.2")
    assert c1["match"] == "score 1.00, length ratio 1"
    assert "secciones-tramos/11/" in c1["source"]
    c2 = by["Alto - Bajo 220 kV C2"]
    assert "section 13" in c2["source"] and c2["i_ka"] == ""
    assert c2["match"].endswith("length ratio ?")
    csv_file = tmp_path / "lines.csv"
    csv_file.write_text(ld.to_csv(rows), encoding="utf-8")
    data = read_line_data(csv_file)
    assert data["5"].i_ka == pytest.approx(1.2)
    net2 = extract_network(dgs, ConvertOptions(line_data=data))
    br = {b.name: b for b in net2.branches}
    assert br["Alto - Bajo 220 kV C1"].x_ohm == pytest.approx(4.0)
    assert br["Alto - Bajo 220 kV C1"].rate_mva == pytest.approx(3**0.5 * 220 * 1.2)
    assert br["Alto - Bajo 220 kV C1"].note.startswith("line-data: Infotécnica")
    assert "Colector Eq PH-11" not in br
    assert net2.approximations["line data from --line-data"] == 2


def test_read_line_data_by_name(tmp_path: Path) -> None:
    f = tmp_path / "l.csv"
    f.write_text(
        "name,r_ohm_km,x_ohm_km\nColector Eq PH-11,0.1,0.2\n,1,1\n", encoding="utf-8"
    )
    data = read_line_data(f)
    assert list(data) == ["Colector Eq PH-11"]
    assert data["Colector Eq PH-11"].source == "l.csv"
    assert data["Colector Eq PH-11"].b_us_km == 0.0
    net = extract_network(
        parse_dgs_text(_case().render()), ConvertOptions(line_data=data)
    )
    br = {b.name: b for b in net.branches}
    assert br["Colector Eq PH-11"].x_ohm == pytest.approx(0.4)
    assert br["Colector Eq PH-11"].rate_mva is None


def test_cli(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = _cache(tmp_path)
    dgs = tmp_path / "case.dgs"
    dgs.write_text(_case().render(), encoding="utf-8")
    out = tmp_path / "lines.csv"
    args = [str(dgs), "--cache-dir", str(cache), "-o", str(out)]
    assert ld.main(args) == 0
    assert json.loads(capsys.readouterr().out) == {
        "rows": 2,
        "left": ["Colector Eq PH-11"],
    }
    assert ld.main([*args, "--cache-dir", str(tmp_path / "none")]) == 0
    assert json.loads(capsys.readouterr().out)["rows"] == 0
    monkeypatch.setattr(sys, "argv", ["pf2gtopt.line_data", *args])
    monkeypatch.delitem(sys.modules, "pf2gtopt.line_data")
    with pytest.raises(SystemExit) as ex:
        runpy.run_module("pf2gtopt.line_data", run_name="__main__")
    assert ex.value.code == 0
