# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sheets, catalog, parameters, documents and DGS helpers."""

from __future__ import annotations

import io
import zipfile
from collections import Counter
from pathlib import Path

import pytest

from gtopt_shared.infotecnica import PoliteCache

from cen_controles import _catalog as cat
from cen_controles import _dgs, _docs, _fetch, _params, _sheets
from cen_controles.tests import synthetic as syn


# --------------------------------------------------------------- sheets
def test_sheet_helpers() -> None:
    rows = _sheets.sheet_rows(syn.GENERADORES[1])
    assert rows[0][0].startswith("15.1") and rows[0][2] == "Validado"
    assert not _sheets.sheet_rows(None)
    assert _sheets.sheet_rows(
        [{"nombre_concepto": "x", "valor_numerico": 2}, "junk"]
    ) == [("x", "2", "")]
    assert _sheets.to_float("158,371 (GNL)") == pytest.approx(158.371)
    assert _sheets.to_float("n/a") is None
    for empty in ("", "N/A", "no aplica", "-", "Pendiente", "0"):
        assert _sheets.is_empty(empty)
    assert not _sheets.is_empty("DCT_ID1")
    assert _sheets.fold("Á é") == "a e"


def test_parse_sheets() -> None:
    s = _sheets.parse_sheets(
        [syn.GENERAL[1], syn.GENERADORES[1], syn.TURBINES[(1, "turbinas-hidraulicas")]]
    )
    assert s.mw() == pytest.approx(300.5)
    assert s.declares("avr_diagram") and s.declares("pss_diagram")
    assert not s.declares("ibr_control")
    assert s.get("gov_maker") == "Woodward" and s.get("droop") == "4 %"
    assert "DCT_ID1_HE BIG U1" in s.doc_refs and "GOV_BIG.pdf" in s.doc_refs
    assert "200" not in s.doc_refs  # numbers are no annex names
    assert _sheets.parse_sheets([syn.GENERAL[3]]).mw() == 90.0
    assert _sheets.parse_sheets([syn.GENERAL[4]]).mw() == 0.0


# --------------------------------------------------------------- fetch
def test_select_documents() -> None:
    docs = syn.DOCS[1]
    sel = _fetch.select_documents(docs, ["DCT_ID1_HE BIG U1", "GOV_BIG.pdf"])
    ids = [d["id"] for d in sel]
    assert 11 in ids and 15 not in ids  # newest copy of a re-upload
    assert 13 in ids and 12 in ids
    assert 14 not in ids and 16 not in ids  # drawing / wrong extension
    assert _fetch.select_documents(docs, [], max_kb=5) == []
    assert _fetch.doc_matches_ref("DCT_ID1_HE BIG U1", "'DCT_ID1_HE BIG U1.pdf")
    assert not _fetch.doc_matches_ref("abc", "ab")


def test_rank_units() -> None:
    mw = {1: 300.0, 2: 150.0, 3: 90.0, 4: 0.0}

    def of(u: dict[str, object]) -> float:
        return mw[int(str(u["id"]))]

    assert [u["id"] for u in _fetch.rank_units(syn.UNITS, of)] == [1, 2, 4]
    assert [u["id"] for u in _fetch.rank_units(syn.UNITS, of, "ibr")] == [3]
    assert len(_fetch.rank_units(syn.UNITS, of, "all")) == 4


class _FailingClient:
    def __init__(self, root: Path) -> None:
        self.cache = PoliteCache(root)

    def key(self, path: str) -> str:
        return path.strip("/").replace("/", "_")

    def ficha(self, element: str, ident: int, slug: str = "general") -> object:
        raise OSError("down")


def test_fetch_unit_error(tmp_path: Path) -> None:
    raw = _fetch.fetch_unit(_FailingClient(tmp_path), syn.UNITS[0])  # type: ignore[arg-type]
    assert raw.errors and raw.uid == 1 and raw.tech == 5 and not raw.is_ibr


# --------------------------------------------------------------- catalog
def test_doc_kinds() -> None:
    assert cat.doc_kinds("DPSS_ID1") == (cat.PSS,)
    assert cat.doc_kinds("DCT_ID1") == (cat.EXC, cat.PSS)
    assert cat.doc_kinds("Homologacion Regulador Velocidad") == (cat.GOV,)
    assert cat.doc_kinds("Informe general") == cat.KINDS


def test_analyse_and_guess() -> None:
    ev = cat.analyse_text(syn.AVR_TEXT, (cat.EXC, cat.PSS))
    g = cat.guess(ev, cat.EXC)
    assert g.model == "vco_BIG [ALSEX]" and g.standard == "ESST1A"
    assert "custom" in g.how and g.found
    ev2 = cat.analyse_text(syn.GAS_TEXT)
    assert cat.guess(ev2, cat.GOV).standard == "GAST"
    assert cat.guess(ev2, cat.EXC).how == "frame: standard"
    assert "mark vi" in ev2.vendors
    ev3 = cat.analyse_text("Se usa el IEEE tipo ST1A y el modelo PSS2B", (cat.EXC,))
    assert cat.guess(ev3, cat.EXC).standard == "ESST1A"
    assert cat.guess(ev3, cat.PSS) == cat.Guess("PSS2B", "PSS2B", "named in text")
    ev4 = cat.analyse_text("modelo “XPSS9” y modelo 'HYGOV'", (cat.PSS,))
    assert cat.guess(ev4, cat.PSS).model == "XPSS9"
    assert cat.guess(ev4, cat.GOV).standard == "HYGOV"
    ev5 = cat.analyse_text("modelo “ZZQ”", (cat.GOV,))
    assert cat.guess(ev5, cat.GOV) == cat.Guess("ZZQ", "", "quoted custom")
    assert not cat.guess(cat.Evidence(), cat.EXC).found
    # frame + a standard name elsewhere in the text
    ev6 = cat.analyse_text("pcu_X: gobernador, equivalente IEEEG1")
    assert cat.guess(ev6, cat.GOV).how == "frame + named in text"
    ev7 = cat.analyse_text("pss_Q: zz", (cat.EXC,))
    ev7.texts[cat.PSS] = []
    assert cat.guess(ev7, cat.PSS).how.startswith("frame: custom")
    ev8 = cat.Evidence()
    ev8.frames[cat.GOV]["pcu_Y"] = 1
    assert cat.guess(ev8, cat.GOV) == cat.Guess("pcu_Y", "", "frame: custom")
    total = cat.Evidence()
    total.merge(ev)
    total.merge(ev2)
    assert total.frames[cat.EXC] == Counter({"vco_BIG": 1, "avr_ESST4B": 1})


@pytest.mark.parametrize(
    ("kind", "text", "model"),
    [
        (cat.EXC, "excitatriz brushless", "ESAC8B"),
        (cat.EXC, "excitatriz de corriente continua", "IEEET1"),
        (cat.EXC, "controlador pid", "ESST4B"),
        (cat.GOV, "inercia del agua tw", "HYGOV"),
        (cat.GOV, "control pid\nturbina francis", "PIDGOV"),
        (cat.GOV, "temperatura de escape", "GGOV1"),
        (cat.GOV, "turbina de vapor recalentamiento", "IEEEG1"),
        (cat.GOV, "motor diesel", "DEGOV1"),
        (cat.GOV, "nada", ""),
        (cat.PSS, "dos entradas", "PSS2B"),
    ],
)
def test_closest(kind: str, text: str, model: str) -> None:
    assert cat.closest(kind, text)[0] == model


@pytest.mark.parametrize(
    ("tech", "gov_type", "name", "model"),
    [
        ("Hidroeléctrica de Embalse", "Digital - PID", "", "PIDGOV"),
        ("Minihidro de pasada", "", "", "HYGOV"),
        ("Termoeléctrica CC", "", "TER X CC1-TG1", "GGOV1"),
        ("Termoeléctrica CC", "", "TER X CC1-TV", "IEEEG1"),
        ("Termoeléctrica CC", "", "TER X U16", "GGOV1"),
        ("Termoeléctrica TV", "", "", "IEEEG1"),
        ("Geotérmica", "", "", "IEEEG1"),
        ("Motor de Combustión Interna", "", "", "DEGOV1"),
        ("Fotovoltaica", "", "", ""),
    ],
)
def test_technology_governor(tech: str, gov_type: str, name: str, model: str) -> None:
    assert cat.technology_governor(tech, gov_type, name)[0] == model
    assert cat.technology_governor("Minihidro", "", "", "control pid")[0] == "PIDGOV"


def test_standard_kind() -> None:
    assert cat.standard_kind("esst1a") == cat.EXC
    assert cat.standard_kind("foo") is None


# --------------------------------------------------------------- params
def test_param_rows() -> None:
    rows = _params.parse_param_rows(syn.AVR_TEXT)
    assert [r["raw"] for r in rows] == ["KA", "TA", "TB", "TC"]
    assert rows[3]["value"] == 2.5 and rows[0]["unit"] == "pu" and rows[0]["page"] == 2
    assert not _params.parse_param_rows("KA 1\nTA 2\n")  # no table hint
    std = _params.standardise(rows, "ESST1A")
    assert [r["std"] for r in std] == ["KA", "TA", "TB", "TC"]
    assert _params.standardise(rows, "")[0]["std"] == ""
    ocr = _params.parse_param_rows(
        "[OCR]\nTabla 8: Parametros\n| Ks1 PSS Gain [pul 15,\nT1 Lead [s] | 0,2\n"
        "T2 Lag [s] 0.02 |\nKp Ganancia [pu] 45\nnot a row\n"
    )
    assert [(r["raw"], r["value"], r["ocr"]) for r in ocr] == [
        ("Ks1", 15.0, True), ("T1", 0.2, True), ("T2", 0.02, True), ("Kp", 45.0, True),
    ]  # fmt: skip


# --------------------------------------------------------------- docs
TEXT = "p1 " + "x" * 80 + "\fp2 needle"


def test_docs(tmp_path: Path) -> None:
    pdf = tmp_path / "a.pdf"
    pdf.write_bytes(b"x")
    calls: list[list[str]] = []

    def run(cmd: list[str]) -> str:
        calls.append(cmd)
        return TEXT

    assert _docs.pdf_text(pdf, tmp_path / "t", run) == TEXT
    assert _docs.pdf_text(pdf, tmp_path / "t", run) == TEXT  # cached
    assert len(calls) == 1
    assert _docs.page_of("p1\fp2 needle", "needle") == 2
    assert _docs.page_of("abc", "zz") == 0
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("dir/", "")
        zf.writestr("dir/m.pdf", b"PDF")
        zf.writestr("notes.txt", b"x")
        zf.writestr("big.pdf", b"x" * 2048)
    z = tmp_path / "d.zip"
    z.write_bytes(buf.getvalue())
    assert [m for m, _ in _docs.zip_pdf_members(z, max_mb=0.001)] == ["dir/m.pdf"]
    files = _docs.pdf_files(z)
    assert [p.name for _, p in files] == ["d_m0.pdf", "d_m1.pdf"]
    assert _docs.pdf_files(z) == files  # members unpacked once
    assert _docs.pdf_files(pdf) == [("a.pdf", pdf)]
    bad = tmp_path / "bad.zip"
    bad.write_bytes(b"nozip")
    assert not _docs.zip_pdf_members(bad)


def test_ocr(tmp_path: Path) -> None:
    pdf = tmp_path / "scan.pdf"
    pdf.write_bytes(b"x")

    def run(cmd: list[str]) -> str:
        if cmd[0] == "pdftotext":
            return "\f\f"
        if cmd[0] == "pdftoppm":
            if cmd[cmd.index("-f") + 1] == "1":
                Path(cmd[-1] + ".png").write_bytes(b"img")
            return ""
        return "vco_SCAN: Regulador"

    text = _docs.pdf_text(pdf, tmp_path / "t", run)
    assert text.startswith(_docs.OCR_MARK) and "vco_SCAN" in text
    assert _docs.page_of(text, "vco_SCAN") == 1
    assert not list((tmp_path / "t" / "ocr_work").glob("*.png"))
    assert _docs.pdf_text(pdf, tmp_path / "u", run, ocr_max_pages=0) == "\f\f"


def test_run_tool(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(_docs.shutil, "which", lambda _: None)
    with pytest.raises(FileNotFoundError):
        _docs.run_tool(["pdftotext", "x"])

    class Proc:
        def __init__(self, rc: int) -> None:
            self.returncode = rc
            self.stdout = b"text"
            self.stderr = b"err"

    monkeypatch.setattr(_docs.shutil, "which", lambda _: "/bin/pdftotext")
    monkeypatch.setattr(_docs.subprocess, "run", lambda *a, **k: Proc(0))
    assert _docs.run_tool(["pdftotext", "x"]) == "text"
    monkeypatch.setattr(_docs.subprocess, "run", lambda *a, **k: Proc(1))
    assert _docs.run_tool(["pdftotext", "x"]) == ""


# --------------------------------------------------------------- dgs
DGS = """****
* header
$$General;FID(a:40);Descr(a:40);Val(a:255)
  1;Version;7.0

$$ElmSym;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);typ_id(p);cCategory(a)
  A GEN1;C;HE BIG U1;F;1;Hidroeléctrica
  A GEN2;C;TER GAS (U1-U2);F;1;Termoeléctrica
  A GEN3;C;"MYSTERY; MACHINE";F;1;Termoeléctrica
  A GEN4;C;TER SMALL;F;1;Termoeléctrica

$$ElmGenstat;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);cCategory(a)
  B G1;C;PFV SOL;F;Fotovoltaica
"""


def test_dgs(tmp_path: Path) -> None:
    f = tmp_path / "x.dgs"
    f.write_text(DGS, encoding="utf-8")
    machines = _dgs.read_machines(f)
    assert [m["loc_name"] for m in machines] == [
        "HE BIG U1", "TER GAS (U1-U2)", "MYSTERY; MACHINE", "TER SMALL", "PFV SOL",
    ]  # fmt: skip
    assert machines[-1]["cls"] == "ElmGenstat"
    units = [
        {
            "infotecnica_id": u["id"],
            "unit_name": u["nombre"],
            "plant": u["central_nombre"],
        }
        for u in syn.UNITS
    ]
    found, unmatched = _dgs.match(units, machines)
    assert {k: v.name for k, v in found.items()} == {
        1: "HE BIG U1", 2: "TER GAS (U1-U2)", 4: "TER SMALL", 3: "PFV SOL",
    }  # fmt: skip
    assert found[1].method == "exact" and found[1].confidence == "high"
    assert unmatched == ["MYSTERY; MACHINE"]


DGS2 = """$$ElmSym;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);typ_id(p);cCategory(a);ngnum(i)
  1;C;HP ALFALFAL U1;F;T1;Hidro;1
  2;C;TER YUNGAY U4_N1;F;T2;Ter;1
  3;C;TER YUNGAY U4_N2;F;T2;Ter;1
  4;C;TER MAPA TG7;F;T1;Ter;1
  5;C;TER EL PEÑON (U1-U50)_N1;F;T2;Ter;2
  6;C;HP ANCOA U1;F;T1;Hidro;1
  7;C;TER OTHER U1;F;T1;Ter;1
  8;C;TER BLOCK;F;T1;Ter;1

$$TypSym;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);sgn(r)
  T1;C;t1;F;100
  T2;C;t2;F;20
"""


def test_dgs_loose(tmp_path: Path) -> None:
    f = tmp_path / "y.dgs"
    f.write_text(DGS2, encoding="utf-8")
    machines = _dgs.read_machines(f)
    assert machines[0]["mva"] == "100" and machines[4]["mva"] == "40"
    units = [
        {
            "infotecnica_id": 1,
            "unit_name": "HP CENTRAL ALFALFAL U1",
            "plant": "x",
            "mw": 90,
        },
        {
            "infotecnica_id": 2,
            "unit_name": "TER YUNGAY U4",
            "plant": "TER YUNGAY",
            "mw": 38,
        },
        {
            "infotecnica_id": 3,
            "unit_name": "TER ARAUCO MAPA TG7",
            "plant": "y",
            "mw": 10,
        },
        {
            "infotecnica_id": 4,
            "unit_name": "TER EL PEÑON (U1-U50)",
            "plant": "z",
            "mw": 35,
        },
        {"infotecnica_id": 5, "unit_name": "HE ANCOA U1", "plant": "a", "mw": ""},
        {"infotecnica_id": 6, "unit_name": "TER NEW U1", "plant": "TER NEW", "mw": 5},
        {
            "infotecnica_id": 7,
            "unit_name": "TER BLOCK U1",
            "plant": "TER BLOCK",
            "mw": 5,
        },
    ]
    found, unmatched = _dgs.match(units, machines)
    got = {k: (v.name, v.method, v.confidence) for k, v in found.items()}
    assert got[1] == ("HP ALFALFAL U1", "loose", "high")
    assert got[2] == ("TER YUNGAY U4_N1;TER YUNGAY U4_N2", "split", "high")
    assert got[3] == ("TER MAPA TG7", "tokens", "low")  # 10 MW on 100 MVA
    assert got[4][1:] == ("split", "high") and got[5][1:] == ("loose", "medium")
    assert got[7] == ("TER BLOCK", "plant", "low")
    assert 6 not in found and unmatched == ["TER OTHER U1"]
    assert "not in DGS" in _dgs.miss_reason(units[5], machines)
    assert "TER OTHER U1" in _dgs.miss_reason({"plant": "TER OTHER"}, machines)


def test_fill_from_siblings() -> None:
    from cen_controles._census import COLUMNS, fill_from_siblings  # noqa: PLC0415

    def row(uid: int, mw: float, **kw: str) -> dict[str, object]:
        r: dict[str, object] = dict.fromkeys(COLUMNS, "")
        r.update(
            infotecnica_id=uid, unit_name=f"U{uid}", plant="P", technology="T", mw=mw
        )
        r.update(kw)
        return r

    a = row(1, 100, exciter_model="vco_X", exciter_std="ESST1A", confidence="medium")
    b = row(
        2, 95, governor_std="IEEEG1", confidence="low", how="governor: sheet: steam"
    )
    c = row(3, 10, confidence="none")
    d = row(4, 100, plant="Q")
    assert fill_from_siblings([a, b, c, d]) == 1
    assert b["exciter_std"] == "ESST1A" and "inferred from sister unit U1" in str(
        b["how"]
    )
    assert (
        b["confidence"] == "low" and not c["exciter_model"] and not d["exciter_model"]
    )


def test_named_underscore() -> None:
    ev = cat.analyse_text(
        "Este modelo (ANSALDO_RAT) y el (ANSALDO_PSS); ANSALDO_OEL; pss_X_PSS"
    )
    assert set(ev.quoted[cat.EXC]) == {"ANSALDO_RAT"}
    assert set(ev.quoted[cat.PSS]) == {"ANSALDO_PSS"}


def test_ibr_models() -> None:
    ev = cat.analyse_text("Modelos WECC REGC_A, REEC-B no, reec_b, REPC A y WT4; PVD1")
    assert set(ev.ibr) == {"REGC_A", "REEC_B", "REPC_A", "WT4", "PVD1"}


def test_rar_members(tmp_path: Path) -> None:
    rar = tmp_path / "9.rar"
    rar.write_bytes(b"Rar!")
    calls: list[list[str]] = []

    def fake(cmd: list[str]) -> bytes:
        calls.append(cmd)
        if cmd[1] == "-tf":
            return b"dir/a.pdf\nnotes.txt\nb.PDF\nempty.pdf\n"
        return {"dir/a.pdf": b"%PDF-a", "b.PDF": b"%PDF-b"}.get(cmd[-1], b"")

    got = _docs.pdf_files(rar, run=fake)
    assert [lbl for lbl, _ in got] == ["9.rar:dir/a.pdf", "9.rar:b.PDF"]
    assert got[0][1].read_bytes() == b"%PDF-a"
    n = len(calls)
    again = _docs.pdf_files(rar, run=fake)
    assert len(calls) == n and [p for _, p in again] == [p for _, p in got]
    assert not _docs.archive_pdf_members(rar, max_mb=1e-6, run=fake)


def test_run_bytes_missing() -> None:
    with pytest.raises(FileNotFoundError):
        _docs.run_bytes(["no-such-tool-xyz"])


def test_dgs_parts() -> None:
    names = [
        "PFV DOMEYKO_A", "PFV DOMEYKO_B", "BESS DOMEYKO_1", "PE KALLPA (U1-U9)",
        "PE KALLPA (U10-U19)", "BESS + PFV COYA_A", "HP COYA U5", "PFV GUANCHOI 01 A",
        "PE SAN PEDRO II (U1-U13)", "PFV SAN PEDRO_A", "PE SAN JUAN 27_turbinas",
    ]  # fmt: skip
    machines = [{"loc_name": n, "mva": "10"} for n in names]
    units = [
        {"infotecnica_id": 1, "unit_name": "PFV DOMEYKO", "plant": "a", "mw": 18},
        {
            "infotecnica_id": 2,
            "unit_name": "PE KALLPA (U1-U19)",
            "plant": "b",
            "mw": 19,
        },
        {"infotecnica_id": 3, "unit_name": "PFV COYA", "plant": "c", "mw": 50},
        {"infotecnica_id": 4, "unit_name": "PFV GUANCHOI", "plant": "d", "mw": 9},
        {"infotecnica_id": 5, "unit_name": "PFV SAN PEDRO", "plant": "e", "mw": 9},
        {
            "infotecnica_id": 6,
            "unit_name": "PE SAN JUAN (U1-U56)",
            "plant": "f",
            "mw": 9,
        },
    ]
    found, _ = _dgs.match(units, machines)
    got = {k: (v.name, v.method, v.confidence) for k, v in found.items()}
    assert got[1] == ("PFV DOMEYKO_A;PFV DOMEYKO_B", "parts", "high")
    assert got[2][0] == "PE KALLPA (U1-U9);PE KALLPA (U10-U19)"
    assert got[3] == ("BESS + PFV COYA_A", "parts", "low")  # 50 MW on 10 MVA
    assert got[4][0] == "PFV GUANCHOI 01 A"
    assert got[5][0] == "PFV SAN PEDRO_A" and got[6][0] == "PE SAN JUAN 27_turbinas"
