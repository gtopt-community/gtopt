# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``leap2gtopt fetch-freedonia`` offline: synthetic text and table images.

No network and no SEI document: the page texts below carry the sentence
shapes the parser looks for with MADE-UP numbers, and the answer tables
are drawn by :mod:`leap2gtopt.tests.table_images` with made-up values
that satisfy the parent = sum-of-children structure.
"""

from __future__ import annotations

# Tests drive the private helpers directly.
# pylint: disable=protected-access

import csv
import hashlib
import io
import json
import subprocess
import urllib.error
from fractions import Fraction
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from leap2gtopt import freedonia
from leap2gtopt.freedonia import (
    EX1_TABLES,
    EX2_TABLES,
    FreedoniaError,
    PdfText,
    ResultTable,
    build_cases,
    default_out_dir,
    download_pdf,
    expected_items,
    fmt,
    growth,
    interp,
    read_result_table,
    run_e2e,
)
from leap2gtopt.main import main
from leap2gtopt.tests.table_images import render_table

# Sentence shapes of the training PDF; every number is invented.
PAGES = {
    13: (
        "In the year 2010, Freedonia's 30 million people are living in "
        "6 million households. Of these households, 20% are in urban areas. "
        "10% of urban households use electric stoves for cooking. The annual "
        "energy intensity of electric stoves is 300 kWh per household, for "
        "natural gas stoves it is 50 cubic meters per household. The average "
        "urban household annually consumes 200 kWh for lighting. 90% of urban "
        "households have refrigerators, which consume 400 kWh per year. Other "
        "devices annually consume 700 kWh per urban household."
    ),
    14: (
        "Charcoal Stove Charcoal 20 % 100 kg LPG Stove LPG 30 % 50 kg "
        "Wood Stove Wood 50 % 400 kg. Only 30% of rural households have "
        "access to grid-connected electricity. 40% of the electrified rural "
        "households own a refrigerator, which consumes 300 kWh per year. All "
        "electrified rural households use electricity for lighting, which "
        "consumes 200 kWh per household. 10% of these households also use "
        "kerosene lamps for additional lighting, using 5 liters per year. "
        "Other electric devices account for 100 kWh per household per year. "
        "Non-electrified households, averaging 50 liters consumption."
    ),
    16: "Households grow from 6 million in the year 2010 at 2% per year.",
    17: (
        "By 2050, 50% of Freedonia's households will be in urban areas. "
        "Preference for electric stoves results in a 60% market share by 2050. "
        "The energy intensity of electric and gas stoves is expected to "
        "decrease by half a percent every year. Annual refrigeration "
        "intensity increases to 500 kWh per household by 2050. Annual "
        "lighting intensity increases to 300 kWh per household by 2050. Other "
        "equipment grows rapidly, at a rate of 1.5% per year. Households with "
        "electricity service to 35% in 2030 and 60% in 2050. The intensity of "
        "electric lighting is expected to increase by 2% per year. Homes "
        "using a refrigerator is expected to increase to 50% in 2030, and 70% "
        "in 2050. Changes so that by 2050, LPG stoves are used by 60% of "
        "households, and charcoal stoves by 20%."
    ),
    34: (
        "Iron and Steel 500,000 tonnes Pulp and paper 300,000 tonnes Other "
        "Industry 2.5 billion USD. Currently, process heat requirements average 20.0 GJ "
        "per tonne. Each tonne of steel requires an average of 2.0 GJ of "
        "electricity use. All process heat requirements of 30.0 GJ per tonne. "
        "Each tonne requires 2 MWh of electricity use. Other industries "
        "consumed a total of 50 Million GJ of energy in 2010. 30% of this "
        "energy was electricity."
    ),
    35: (
        "Natural gas is expected to provide for 20% of process heat "
        "requirements by 2050. Natural gas boilers are 20% more efficient "
        "than coal boilers. Coal * 0.8 Two new plants: one in 2020 and one in "
        "2030. Each will add 50 thousand tonnes per year. Output of other "
        "industries is expected to grow at a rate of 2.5% per year. The fuel "
        "share of electricity is expected to rise to 60% by the year 2050."
    ),
    36: (
        "In the year 2010, cars were estimated to have traveled about 10 "
        "billion km; buses traveled about 2 billion km. Occupants (load "
        "factor) of 2 people, while the similar average for buses is 30 "
        "passengers. A fuel economy of about 10 km/liter of gasoline. Buses "
        "travel about 4 km/liter of diesel. The railroad reports 10 billion "
        "passenger-km traveled."
    ),
    37: (
        "30% of rail transit is by electric trains. The energy intensity of "
        "electric trains is 0.2 kWh per passenger-km. The energy intensity of "
        "diesel trains is 50% higher than that of electric trains."
    ),
    38: (
        "An average of 200 tonne-km of freight is transported. 80% of freight "
        "transport is by road. Road transport uses an average of 5 MJ of "
        "diesel. Diesel freight trains have an energy intensity of 2 "
        "MJ/tonne-km. The elasticity of demand for travel with respect to "
        "income is 1.2). The total population is growing at 1.5% per year. "
        "Income grows from its current level, $2000, at a rate of 3% per year "
        "through 2050. Cars are expected to account for 70% of passenger road "
        "traffic by 2050. The demand for freight transport is expected to grow at a rate of "
        "1% per year. All modes are expected improve by 1% per year, except "
        "for cars, which are expected to improve by 2% per year."
    ),
    40: (
        "Buildings utilized a total of 200 million square meters of floor "
        "space. Total final energy consumption for heating purposes was 30 "
        "million GJ in 2010. Fuel oil and electricity each currently supply "
        "half of the total heating energy. Electric heaters have an "
        "efficiency of nearly 100%, fuel oil boiler efficiencies average 60%, "
        "natural gas boilers have 90% efficiency. Floor space is expected to "
        "grow at a rate of 2% per year. Intensity is expected to decline by 2% "
        "per year, until 2050. Penetration (i.e. share of floor space) of 30%, "
        "fuel oil boilers decline to only a 20% market share. Fuel oil "
        "systems are expected to reach an efficiency of 70% by 2050, and "
        "natural gas systems are expected to reach an efficiency of 95% by "
        "2050."
    ),
}


def _text(*subs: tuple[int, str, str]) -> PdfText:
    """The synthetic pages, with ``(page, old, new)`` substitutions."""
    pages = dict(PAGES)
    for page, old, new in subs:
        assert old in pages[page]
        pages[page] = pages[page].replace(old, new)
    return PdfText(None, pages)


def _values(table: ResultTable, seed: int) -> list[list[str]]:
    """Made-up one-decimal values with parents = sums of their children."""
    rng = np.random.default_rng(seed)
    n, ncol = len(table.rows), len(table.years)
    tenths = [[0] * ncol for _ in range(n)]
    last = n - 1
    for i in range(last - 1, -1, -1):
        depth = table.rows[i][0]
        kids = []
        for j in range(i + 1, last):
            if table.rows[j][0] <= depth:
                break
            if table.rows[j][0] == depth + 1:
                kids.append(j)
        for col in range(ncol):
            tenths[i][col] = (
                sum(tenths[j][col] for j in kids) if kids else int(rng.integers(0, 400))
            )
    for col in range(ncol):
        tenths[last][col] = sum(
            tenths[j][col] for j in range(last) if table.rows[j][0] == 0
        )
    return [["-" if v == 0 else f"{v // 10}.{v % 10}" for v in row] for row in tenths]


def _image(table: ResultTable, cells: list[list[str]], **kw: Any) -> np.ndarray:
    rows = [(r[0], c) for r, c in zip(table.rows, cells)]
    return render_table(table.size, [str(y) for y in table.years], rows, **kw)


def _images(tables: tuple[ResultTable, ...] = (*EX1_TABLES, *EX2_TABLES)) -> Any:
    out: dict[int, list[np.ndarray]] = {}
    for seed, table in enumerate(tables):
        out.setdefault(table.page, []).append(_image(table, _values(table, seed)))
    return out


SMALL = ResultTable(
    9,
    "small",
    (200, 120),
    (2030, 2050),
    ((0, "A", "@"), (1, "B", "@"), (1, "C", None), (0, "Total", None)),
    "branch",
    "Top",
)
SMALL_CELLS = [["5.0", "7.5"], ["2.0", "3.5"], ["3.0", "4.0"], ["5.0", "7.5"]]


def test_formatting() -> None:
    assert fmt(Fraction(12)) == "12"
    assert fmt(Fraction(43, 5)) == "8.6"
    assert fmt(Fraction(200, 3)) == repr(200 / 3)
    assert growth(Fraction(-1, 2)) == "Growth(-0.5%)"
    assert interp(Fraction(2030), Fraction(5, 2)) == "Interp(2030, 2.5)"


def test_ex1_rows_from_text() -> None:
    rows = ex1 = freedonia.ex1_rows(_text())
    by = {(b, v, s): e for b, v, s, _u, _f, e in ex1}
    hh = "Demand\\Household"
    assert by[(hh, "Activity Level", "Current Accounts")] == "6"
    assert by[(hh, "Activity Level", "Baseline")] == "Growth(2%)"
    assert by[(hh + "\\Urban", "Activity Level", "Baseline")] == "Interp(2050, 50)"
    stoves = hh + "\\Urban\\Electrified\\Cooking\\Electric Stoves"
    assert by[(stoves, "Final Energy Intensity", "Baseline")] == "Growth(-0.5%)"
    rel = hh + "\\Rural\\Electrified"
    assert by[(rel, "Activity Level", "Baseline")] == "Interp(2030, 35, 2050, 60)"
    wood = hh + "\\Rural\\Non Electrified\\Cooking\\Wood Stove"
    assert by[(wood, "Final Energy Intensity", "Current Accounts")] == "400"
    assert len(rows) == 63


def test_ex1_stove_trend_in_percent() -> None:
    text = _text((17, "half a percent", "0.7%"))
    stoves = "Demand\\Household\\Urban\\Electrified\\Cooking\\Electric Stoves"
    rows = [
        r for r in freedonia.ex1_rows(text) if r[0] == stoves and r[2] == "Baseline"
    ]
    assert rows[-1][5] == "Growth(-0.7%)"


def test_ex1_cooking_shares_must_add_up() -> None:
    with pytest.raises(FreedoniaError, match="page 14: cooking table shares"):
        freedonia.ex1_rows(_text((14, "Wood Stove Wood 50", "Wood Stove Wood 40")))


def test_ex2_rows_from_text() -> None:
    by = {(b, v, s): e for b, v, s, _u, _f, e in freedonia.ex2_rows(_text())}
    ca = "Current Accounts"
    p = "Demand\\Transport\\Passenger"
    # pkm = 10*2 + 2*30 + 10 = 90 billion over 30 million people.
    assert by[(p, "Activity Level", ca)] == "3000"
    assert by[(p + "\\Road", "Activity Level", ca)] == repr(100 * 80 / 90)
    assert by[(p + "\\Road\\Cars", "Activity Level", ca)] == "25"
    assert by[(p + "\\Road\\Cars", "Final Energy Intensity", ca)] == repr(1 / 20)
    assert by[(p + "\\Rail\\Diesel", "Final Energy Intensity", ca)] == "0.3"
    assert by[(p, "Activity Level", "Baseline")] == "GrowthAs(Key\\Income, 1.2)"
    steel = "Demand\\Industry\\Iron and Steel\\Heat\\Natural Gas Boiler"
    assert by[(steel, "Final Energy Intensity", ca)] == "16"
    pulp = "Demand\\Industry\\Pulp and Paper"
    assert (
        by[(pulp, "Activity Level", "Baseline")] == "Step(2020, 350000, 2030, 400000)"
    )
    other = "Demand\\Industry\\Other Industry"
    assert by[(other, "Final Energy Intensity", ca)] == "0.02"
    heat = "Demand\\Commercial\\Space Heating"
    # useful = 15*1.0 + 15*0.6 = 24 MGJ over 200 Mm2.
    assert by[(heat, "Useful Energy Intensity", ca)] == "0.12"
    assert by[(heat + "\\Residual Fuel Oil", "Activity Level", ca)] == repr(
        100 * 9 / 24
    )
    assert by[("Key\\Income", "Activity Level", "Baseline")] == "Growth(3%)"


def test_ex2_gas_factor_must_match_efficiency() -> None:
    with pytest.raises(FreedoniaError, match="page 35: 'Coal \\* 0.9' disagrees"):
        freedonia.ex2_rows(_text((35, "Coal * 0.8", "Coal * 0.9")))


def test_missing_and_ambiguous_sentences() -> None:
    with pytest.raises(FreedoniaError, match="page 13: households: expected one"):
        freedonia.ex1_rows(_text((13, "living in", "living near")))
    doubled = PdfText(None, {13: PAGES[13] + " " + PAGES[13]})
    with pytest.raises(FreedoniaError, match="found 2"):
        doubled.num(13, r"living in (\d+) million", "x")
    with pytest.raises(FreedoniaError, match="page 99: no text"):
        PdfText(None).page(99)


def test_pdftotext(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    seen: list[list[str]] = []

    def fake_run(cmd: list[str], **_kw: Any) -> subprocess.CompletedProcess[bytes]:
        seen.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, "a’b\n  c“d”".encode(), b"")

    monkeypatch.setattr(freedonia.shutil, "which", lambda _exe: "/bin/pdftotext")
    monkeypatch.setattr(freedonia.subprocess, "run", fake_run)
    text = PdfText(tmp_path / "x.pdf")
    assert text.page(3) == 'a\'b c"d"'
    assert text.page(3) == 'a\'b c"d"'  # cached: one call
    assert len(seen) == 1 and seen[0][:6] == [
        "/bin/pdftotext",
        "-layout",
        "-f",
        "3",
        "-l",
        "3",
    ]
    monkeypatch.setattr(freedonia.shutil, "which", lambda _exe: None)
    with pytest.raises(FreedoniaError, match="pdftotext"):
        PdfText(tmp_path / "x.pdf").page(1)


def test_read_result_table_and_items() -> None:
    img = _image(SMALL, SMALL_CELLS)
    values = read_result_table(SMALL, [img, np.zeros((5, 5, 3), np.uint8)])
    assert values[0] == [5.0, 7.5]
    assert expected_items(SMALL, values) == [
        ("Top\\A", 2030, 5.0),
        ("Top\\A", 2050, 7.5),
        ("Top\\A\\B", 2030, 2.0),
        ("Top\\A\\B", 2050, 3.5),
    ]


@pytest.mark.parametrize(
    ("change", "msg"),
    [
        (
            {"cells": [["5.0", "7.5"], ["2.0", "3.5"], ["3.0", "9.0"], ["5.0", "7.5"]]},
            "row 'A' 2050 = 7.5 but its 2 sub-rows add up to 12.5",
        ),
        (
            {"cells": [["5.0", "75"], ["2.0", "3.5"], ["3.0", "4.0"], ["5.0", "75"]]},
            "'75' is not a one-decimal number",
        ),
        (
            {
                "rows": (
                    (0, "A", "@"),
                    (0, "B", "@"),
                    (1, "C", None),
                    (0, "Total", None),
                )
            },
            "row 'B' is indented at depth 1, expected 0",
        ),
        (
            {"rows": ((0, "A", "@"), (1, "B", "@"), (0, "Total", None))},
            "4 rows in the image, expected 3",
        ),
        ({"years": (2030, 2040)}, "header years"),
        ({"size": (10, 10)}, "expected one 10x10 image, found 0"),
    ],
)
def test_read_result_table_errors(change: dict[str, Any], msg: str) -> None:
    cells = change.pop("cells", SMALL_CELLS)
    img = _image(SMALL, cells)
    table = ResultTable(**{**SMALL.__dict__, **change})
    with pytest.raises(FreedoniaError, match=msg.replace("(", "\\(")):
        read_result_table(table, [img])


def test_read_result_table_column_and_glyph_errors() -> None:
    img = _image(SMALL, SMALL_CELLS)
    shifted = img.copy()
    y = 6 + 22 * 2  # body row "B"
    shifted[y : y + 9, 100:192] = shifted[y : y + 9, 92:184]
    shifted[y : y + 9, 92:100] = shifted[y + 10, 92:100]
    with pytest.raises(FreedoniaError, match="out of the 2030 column"):
        read_result_table(SMALL, [shifted])
    smudged = img.copy()
    smudged[y : y + 9, 150:156] = 0
    with pytest.raises(FreedoniaError, match="unknown glyph|cannot split"):
        read_result_table(SMALL, [smudged])


def test_build_cases(tmp_path: Path) -> None:
    cases = build_cases(
        _text(), _images(), tmp_path, pdf_sha="ab" * 32, day="2000-01-01"
    )
    ex1, ex2 = cases
    assert [c.name for c in cases] == ["freedonia_ex1", "freedonia_ex2"]
    with (ex1 / "inputs.csv").open(newline="", encoding="utf-8") as fh:
        rows = list(csv.reader(fh))
    assert rows[0] == ["Branch", "Variable", "Scenario", "Units", "Fuel", "Expression"]
    assert len(rows) == 64
    with (ex1 / "expected.csv").open(newline="", encoding="utf-8") as fh:
        exp1 = list(csv.DictReader(fh))
    fuel_rows = [r for r in exp1 if r["kind"] == "fuel"]
    assert {r["item"] for r in fuel_rows} >= {"electricity", "TOTAL", "biomass"}
    assert len(exp1) == 4 * (7 + 24)
    assert any(r["item"] == "Urban\\Electrified\\Cooking" for r in exp1)
    with (ex2 / "expected.csv").open(newline="", encoding="utf-8") as fh:
        exp2 = list(csv.DictReader(fh))
    assert len(exp2) == 2 * (6 + 9 + 10 + 4) + 4 * 4
    assert {r["sector"] for r in exp2} == {"", "Industry", "Transport", "Commercial"}
    assert any(r["item"] == "Transport\\Freight\\Rail" for r in exp2)
    fuel_map = json.loads((ex2 / "fuel_map.json").read_text(encoding="utf-8"))
    assert fuel_map["Gasoline"] == {"fuel": "gasoline", "physical": {"m3": 33.2}}
    assert fuel_map["LPG"] == freedonia.FUEL_MAP_EX1["LPG"]
    case = json.loads((ex2 / "case.json").read_text(encoding="utf-8"))
    assert case["inputs"][0] == "../freedonia_ex1/inputs.csv"
    sources = (ex1 / "SOURCES.txt").read_text(encoding="utf-8")
    assert freedonia.PDF_URL in sources and "ab" * 32 in sources
    assert "no redistribution licence" in sources
    assert (ex1 / "scenarios.csv").read_text(encoding="utf-8").splitlines() == [
        "Scenario,Parent",
        "Baseline,Current Accounts",
    ]


def _fake_fetch(payload: bytes) -> Any:
    calls: list[str] = []

    def fetch(url: str, dest: Path) -> None:
        calls.append(url)
        dest.write_bytes(payload)

    fetch.calls = calls  # type: ignore[attr-defined]
    return fetch


def test_download_pdf_pins_sha(tmp_path: Path) -> None:
    payload = b"%PDF-1.4 fake"
    sha = hashlib.sha256(payload).hexdigest()
    dest = tmp_path / "d" / "doc.pdf"
    fetch = _fake_fetch(payload)
    assert download_pdf(dest, url="u", sha256=sha, fetch=fetch) == dest
    assert dest.read_bytes() == payload and fetch.calls == ["u"]
    # Present with the pinned hash: reused, not fetched again.
    download_pdf(dest, url="u", sha256=sha, fetch=fetch)
    assert fetch.calls == ["u"]


def test_download_pdf_sha_mismatch(tmp_path: Path) -> None:
    dest = tmp_path / "doc.pdf"
    with pytest.raises(FreedoniaError, match="does not match the pinned"):
        download_pdf(dest, url="u", sha256="0" * 64, fetch=_fake_fetch(b"other"))
    assert not dest.exists()
    assert not list(tmp_path.iterdir())  # no temporary left behind
    dest.write_bytes(b"tampered")
    with pytest.raises(FreedoniaError, match="SHA-256"):
        download_pdf(dest, url="u", sha256="0" * 64, fetch=_fake_fetch(b"x"))


class _Response(io.BytesIO):
    def __enter__(self) -> _Response:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()


def test_fetch_urllib(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    seen: list[Any] = []

    def urlopen(req: Any, context: Any) -> _Response:
        seen.append((req.full_url, req.get_header("User-agent"), context))
        return _Response(b"bytes")

    monkeypatch.setattr(freedonia.urllib.request, "urlopen", urlopen)
    freedonia._fetch("https://example.invalid/x.pdf", tmp_path / "x")
    assert (tmp_path / "x").read_bytes() == b"bytes"
    assert seen[0][:2] == ("https://example.invalid/x.pdf", "gtopt-fetch")

    def refuse(_req: Any, context: Any) -> _Response:
        raise urllib.error.URLError("no route")

    monkeypatch.setattr(freedonia.urllib.request, "urlopen", refuse)
    with pytest.raises(FreedoniaError, match="download of .* failed"):
        freedonia._fetch("https://example.invalid/x.pdf", tmp_path / "y")


def test_default_out_dir(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    env = {"LEAP2GTOPT_CASES_DIR": f"{tmp_path}/a:{tmp_path}/b"}
    assert default_out_dir(env) == tmp_path / "a"
    monkeypatch.setenv("HOME", str(tmp_path))
    assert default_out_dir({}) == tmp_path / "data" / "fuentes" / "leap_models"


def test_run_e2e(tmp_path: Path) -> None:
    seen: dict[str, Any] = {}

    def runner(cmd: list[str], **kw: Any) -> subprocess.CompletedProcess[bytes]:
        seen.update(cmd=cmd, **kw)
        return subprocess.CompletedProcess(cmd, 3)

    rc = run_e2e([tmp_path / "a", tmp_path / "b"], "/x/gtopt", runner=runner)
    assert rc == 3
    assert seen["cmd"][-1].endswith("test_external_cases.py")
    assert seen["env"]["LEAP2GTOPT_CASES_DIR"] == f"{tmp_path}/a:{tmp_path}/b"
    assert seen["env"]["GTOPT_BIN"] == "/x/gtopt"
    assert (Path(seen["cwd"]) / "leap2gtopt").is_dir()
    run_e2e([tmp_path], None, runner=runner)
    assert "-m" in seen["cmd"]


def _patch_pdf(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(freedonia, "PdfText", lambda _pdf: _text())
    monkeypatch.setattr(freedonia, "_pdf_images", lambda _pdf, _pages: _images())


def test_fetch_main_downloads_and_builds(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    payload = b"%PDF fake"
    monkeypatch.setattr(freedonia, "PDF_SHA256", hashlib.sha256(payload).hexdigest())
    monkeypatch.setattr(freedonia, "_fetch", _fake_fetch(payload))
    monkeypatch.setattr(
        freedonia,
        "download_pdf",
        lambda dest: download_pdf(
            dest, sha256=freedonia.PDF_SHA256, fetch=_fake_fetch(payload)
        ),
    )
    _patch_pdf(monkeypatch)
    runs: list[Any] = []
    monkeypatch.setattr(
        freedonia, "run_e2e", lambda cases, gbin: runs.append((cases, gbin)) or 0
    )
    assert (
        main(["fetch-freedonia", "--out", str(tmp_path), "--run", "--gtopt-bin", "/g"])
        == 0
    )
    assert (tmp_path / freedonia.PDF_DIR / "SOURCES.txt").is_file()
    assert (tmp_path / "freedonia_ex2" / "expected.csv").is_file()
    assert runs and runs[0][1] == "/g"


def test_fetch_main_local_pdf(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    pdf = tmp_path / "local.pdf"
    pdf.write_bytes(b"local")
    monkeypatch.setattr(freedonia, "PDF_SHA256", hashlib.sha256(b"local").hexdigest())
    _patch_pdf(monkeypatch)
    assert main(["fetch-freedonia", "--out", str(tmp_path), "--pdf", str(pdf)]) == 0
    assert not (tmp_path / freedonia.PDF_DIR).exists()
    # Missing file and wrong hash: exit code 2, nothing written.
    assert (
        main(
            [
                "fetch-freedonia",
                "--out",
                str(tmp_path / "o"),
                "--pdf",
                str(tmp_path / "nope.pdf"),
            ]
        )
        == 2
    )
    pdf.write_bytes(b"changed")
    assert (
        main(["fetch-freedonia", "--out", str(tmp_path / "o"), "--pdf", str(pdf)]) == 2
    )
    assert not (tmp_path / "o").exists()


def test_pdf_images_errors(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    monkeypatch.setattr(freedonia.shutil, "which", lambda _exe: None)
    monkeypatch.setattr("leap2gtopt.pdf_tables.shutil.which", lambda _exe: None)
    with pytest.raises(FreedoniaError, match="pdfimages"):
        freedonia._pdf_images(tmp_path / "x.pdf", {19})


def test_fetch_refuses_non_https(tmp_path: Path) -> None:
    with pytest.raises(FreedoniaError, match="non-https"):
        freedonia._fetch("file:///etc/passwd", tmp_path / "x")
