# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the DataGTT table parser and the case builder.

The dataset PDF is not in the repository, so the parser runs on a
synthetic ``pdftotext -layout`` text with the same captions and record
counts (:func:`_render`).  Values mirror the DataGTT ones where the
builder's logic depends on them (storage map, trailer starts, roads).
"""

from __future__ import annotations

import json
import shutil
from pathlib import Path

import pytest

from pdftables2gtopt.__main__ import main
from pdftables2gtopt.model import (
    build_case,
    damaged_repairs,
    trailer_assignment,
    travel_times,
)
from pdftables2gtopt.tables import TableParseError, parse_tables
from pdftables2gtopt.writer import write_case

#: Table 13-like road network (id, a, b, minutes) with the DataGTT
#: shortest times: road node 1 reaches stations (4, 7, 12) in (20, 20, 40)
#: min, road node 6 in (30, 40, 20) min.
_EDGES = [
    (1, 2, 10),
    (2, 4, 10),
    (1, 3, 10),
    (3, 7, 10),
    (6, 5, 15),
    (5, 4, 15),
    (6, 12, 20),
    (4, 12, 20),
    (12, 7, 20),
    (8, 9, 20),
    (9, 10, 20),
    (10, 11, 20),
    *((n, n + 1, 20) for n in range(12, 20)),
]
ROADS = [(i, a, b, m) for i, (a, b, m) in enumerate(_EDGES, start=1)]


def _render(
    *,
    damaged_lines: str = "(24,23)  (6,7)",
    damaged_pipes: str = "(19,20)  (3,2)",
    damaged_comp: str = "(18,17)",
    starts: str = "#1,#1,#6,#6",
) -> str:
    """A ``pdftotext -layout``-like text of every DataGTT table."""
    out: list[str] = ["Table 1: Parameters of distribution lines"]
    out += [f"  {n}  {n + 1}  0.0922  0.047" for n in range(1, 33)]
    out += [
        f"  {a}  {b}  0.5  0.5"
        for a, b in ((8, 21), (9, 15), (12, 22), (18, 33), (25, 29))
    ]
    out += ["Table 2: Parameters of distribution nodes", "Node  P  Q  Value"]
    out += [
        f"  {n}  {0 if n == 1 else 100}  60  {2 + n % 3}  0.9  0.9  1.1"
        for n in range(1, 34)
    ]
    out += [
        "Table 3: Parameters of damaged distribution lines and repaired time",
        f"   Line   {damaged_lines}",
        "   Repaired time (min)   240   420",
        "2. Parameters for the gas network",
        "Table 4: Parameters of gas nodes",
    ]
    out += [f"  {n}  {5 if n % 4 == 0 else 0}  0  0" for n in range(1, 21)]
    out += ["Table 5: Parameters of gas pipeline"]
    pipes = [(i, i + 1) for i in range(1, 17)] + [(19, 20)]
    out += [f"  {i}  {a}  {b}  0.25" for i, (a, b) in enumerate(pipes, start=1)]
    out += [
        "Table 6: Parameters of gas compressor",
        "  1  9  5  1.1",
        "  2  17  18  1.1s",
        "Table 7: Parameters of gas sources",
        "  1  1  6000  0",
        "  2  8  6000  0",
        "Table 8: Parameters of gas-fired generators",
        "  1  3000  3000  13  9",
        "  2  3000  3000  21  3",
        "  3  3000  3000  31  11",
        "Table 9: Parameters of gas storage",
        "   Distribution node   13   21   31",
        "   Gas node            3    9    11",
        "   Transportation node 4    7    12",
        "Table 10: Parameters of damaged gas pipeline lines and repaired time",
        f"   Pipeline   {damaged_pipes}",
        "   Repaired time (min)   300   480",
        "Table 11: Parameters of damaged gas compressors and repaired time",
        f"   Compressor   {damaged_comp}",
        "   Repaired time (min)   360",
        "Table 12: Parameters of damaged gas source and repaired time",
        "   Gas source node   1   8",
        "   Repaired time (min)   660   700",
        "3. Parameters for the transportation network",
        "Table 13: Parameters of the transportation network",
    ]
    out += [f"  {i}  {a}  {b}  {m}" for i, a, b, m in ROADS]
    out += [
        "4. Parameters for trailers",
        "    LNG capacity: 15 tons.",
        "    Maximum charging/discharging rate x/y : 30 tons/h",
        "    Charge/discharge efficiency a/b : 0.9999",
        f"the trailers' initial locations are node {starts} in the network.",
    ]
    return "\n".join(out) + "\n"


def test_parse_counts_and_damage_either_orientation() -> None:
    t = parse_tables(_render())
    assert len(t.dist_lines) == 37
    assert len(t.loads) == 33
    assert t.damaged_lines == {(24, 23): 240, (6, 7): 420}
    comps = {(c.node_in, c.node_out): c.repair_min for c in t.compressors}
    # Table 11 prints (18,17); the compressor is 17 -> 18
    assert comps == {(9, 5): None, (17, 18): 360}
    assert t.trailers is not None and t.trailers.start_nodes == (1, 1, 6, 6)


def test_unknown_damaged_compressor_is_an_error() -> None:
    with pytest.raises(TableParseError, match="matches no compressor"):
        parse_tables(_render(damaged_comp="(17,19)"))


def test_trailer_assignment_four_trailers_cover_every_station() -> None:
    t = parse_tables(_render())
    assert trailer_assignment(t) == [
        ("tank_gn3", 3, 20),
        ("tank_gn9", 9, 20),
        ("tank_gn11_a", 11, 20),
        ("tank_gn11_b", 11, 20),
    ]
    times = travel_times(t)
    assert (times[(1, 4)], times[(1, 7)], times[(6, 12)]) == (20, 20, 20)


def test_trailer_assignment_follows_the_parsed_starts() -> None:
    """Different starts -> a different (still covering) assignment."""
    t = parse_tables(_render(starts="#6,#6,#1,#6"))
    tanks = trailer_assignment(t)
    assert len(tanks) == 4
    assert {gn for _, gn, _ in tanks} == {3, 9, 11}


def test_trailer_assignment_without_storage_raises() -> None:
    t = parse_tables(_render())
    t.storage = None
    with pytest.raises(ValueError, match="Table 9"):
        trailer_assignment(t)


def test_damaged_repairs_matches_either_orientation() -> None:
    pairs = [(1, 2), (2, 3), (3, 4)]
    assert damaged_repairs({(2, 1): 60, (3, 4): 120}, pairs, "line") == [
        60,
        None,
        120,
    ]
    with pytest.raises(ValueError, match=r"damaged line \(5,6\) matches no line"):
        damaged_repairs({(5, 6): 60}, pairs, "line")
    with pytest.raises(ValueError, match="matches no"):
        damaged_repairs({(2, 1): 60}, pairs, "compressor", directed=True)


def test_build_case_tanks_and_outages() -> None:
    case = build_case(parse_tables(_render()))
    sys_ = case["system"]
    tanks = sys_["lng_terminal_array"]
    assert [x["name"] for x in tanks] == [
        "tank_gn3",
        "tank_gn9",
        "tank_gn11_a",
        "tank_gn11_b",
    ]
    assert [x["uid"] for x in tanks] == [1, 2, 3, 4]
    lines = {x["name"]: x for x in sys_["line_array"]}
    # Table 3 prints (24,23): the line l23_24 is out until stage 5
    assert lines["l23_24"]["in_service"][:5] == [[0]] * 4 + [[1]]
    assert "in_service" not in lines["l1_2"]
    pipes = {x["name"]: x for x in sys_["gas_pipe_array"]}
    # Table 10 prints (3,2): pipe p2_3 is out until stage 9
    assert pipes["p2_3"]["active"][:9] == [0] * 8 + [1]
    assert "active" not in pipes["p1_2"]
    # Table 2 value $/kW read as $/kWh -> $/MWh (x1000)
    demands = {x["name"]: x for x in sys_["demand_array"]}
    assert demands["d2"]["fcost"] == 1000.0 * (2 + 2 % 3)


def test_build_case_rejects_unmatched_damaged_line() -> None:
    t = parse_tables(_render(damaged_lines="(2,9)  (6,7)"))
    with pytest.raises(ValueError, match=r"damaged line \(2,9\)"):
        build_case(t)


def test_build_case_rejects_unmatched_damaged_pipe() -> None:
    t = parse_tables(_render(damaged_pipes="(19,20)  (2,7)"))
    with pytest.raises(ValueError, match=r"damaged pipeline \(2,7\)"):
        build_case(t)


def test_write_case(tmp_path: Path) -> None:
    out = write_case(parse_tables(_render()), tmp_path)
    assert out == tmp_path / "lng_trailer_pgds33" / "lng_trailer_pgds33.json"
    data = json.loads(out.read_text(encoding="utf-8"))
    assert len(data["system"]["lng_terminal_array"]) == 4


@pytest.mark.skipif(shutil.which("pdftotext") is None, reason="needs pdftotext")
# ── error handling (1.5.0 review, [regresión]) ────────────────────────────


@pytest.mark.parametrize("cmd", [["travel"], ["write", "cases"]])
def test_missing_pdf_is_rc_2(
    tmp_path: Path, cmd: list[str], capsys: pytest.CaptureFixture[str]
) -> None:
    """FileNotFoundError reached the user as a traceback."""
    assert main([*cmd, "--pdf", str(tmp_path / "nope.pdf")]) == 2
    assert "pdftables2gtopt: error:" in capsys.readouterr().err


@pytest.mark.skipif(shutil.which("pdftotext") is None, reason="needs pdftotext")
def test_bad_inputs_are_rc_2(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """A corrupt zip (BadZipFile), a non-PDF (pdftotext CalledProcessError)
    and a PDF without the tables (TableParseError) give rc 2, no traceback."""
    bad_zip = tmp_path / "DataGTT.zip"
    bad_zip.write_bytes(b"PK\x03\x04 not a zip")
    assert main(["travel", "--pdf", str(bad_zip)]) == 2
    assert "not a readable zip" in capsys.readouterr().err
    not_pdf = tmp_path / "x.pdf"
    not_pdf.write_bytes(b"\x00\x01 not a pdf")
    assert main(["travel", "--pdf", str(not_pdf)]) == 2
    assert "pdftotext failed" in capsys.readouterr().err


def test_pdftotext_timeout_and_undecodable(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    import subprocess  # pylint: disable=import-outside-toplevel

    from pdftables2gtopt import tables  # pylint: disable=import-outside-toplevel

    pdf = tmp_path / "x.pdf"
    pdf.write_bytes(b"%PDF-1.4")
    monkeypatch.setattr(tables.shutil, "which", lambda _n: "/usr/bin/pdftotext")

    def _timeout(*_a, **_k):
        raise subprocess.TimeoutExpired("pdftotext", 1)

    monkeypatch.setattr(tables.subprocess, "run", _timeout)
    assert main(["travel", "--pdf", str(pdf)]) == 2
    assert "timed out" in capsys.readouterr().err

    class _Proc:  # pylint: disable=too-few-public-methods
        stdout = b"\xff\xfe\xfa"

    monkeypatch.setattr(tables.subprocess, "run", lambda *_a, **_k: _Proc())
    assert main(["travel", "--pdf", str(pdf)]) == 2
    assert "not UTF-8" in capsys.readouterr().err
    monkeypatch.setattr(
        tables.subprocess,
        "run",
        lambda *_a, **_k: type("P", (), {"stdout": b"no tables"})(),
    )
    assert main(["travel", "--pdf", str(pdf)]) == 2
    assert "caption not found" in capsys.readouterr().err


def test_cli_write_and_travel(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """``write`` and ``travel`` on the rendered tables (pdftotext mocked)."""
    from pdftables2gtopt import (  # pylint: disable=import-outside-toplevel
        __main__ as cli,
    )

    monkeypatch.setattr(cli, "extract_text", lambda _p: _render())
    assert main(["travel", "--pdf", "DataGTT.pdf"]) == 0
    out = capsys.readouterr().out
    assert "shortest travel time" in out and "start \\ station" in out
    assert main(["write", str(tmp_path), "--pdf", "DataGTT.pdf"]) == 0
    out = capsys.readouterr().out
    assert out.startswith("wrote ") and "gas node gn" in out


def test_zip_member_outside_tmpdir_is_not_read(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A ``../`` PDF member is read from the extraction dir, never beside it."""
    import zipfile  # noqa: PLC0415

    from pdftables2gtopt import tables  # noqa: PLC0415

    archive = tmp_path / "DataGTT.zip"
    with zipfile.ZipFile(archive, "w") as zf:
        zf.writestr("../../evil.pdf", b"%PDF-1.4 member")
    seen: list[tuple[Path, bytes]] = []

    def fake_run(cmd, **_kw):  # noqa: ANN001, ANN202
        target = Path(cmd[-2])
        seen.append((target, target.read_bytes() if target.is_file() else b""))

        class _P:
            stdout = b""

        return _P()

    monkeypatch.setattr(tables.shutil, "which", lambda _n: "/usr/bin/pdftotext")
    monkeypatch.setattr(tables.subprocess, "run", fake_run)
    tables.extract_text(archive)
    assert len(seen) == 1
    target, data = seen[0]
    assert ".." not in target.parts
    assert data == b"%PDF-1.4 member"


def test_zip_bomb_pdf_member_refused(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The PDF member's declared size is checked against the extraction cap."""
    import zipfile  # noqa: PLC0415

    from gtopt_shared.safe_archive import ArchiveLimitError  # noqa: PLC0415
    from pdftables2gtopt import tables  # noqa: PLC0415

    archive = tmp_path / "DataGTT.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("DataGTT.pdf", b"\0" * 4096)
    monkeypatch.setenv("GTOPT_MAX_EXTRACT_BYTES", "1024")
    monkeypatch.setattr(tables.shutil, "which", lambda _n: "/usr/bin/pdftotext")
    with pytest.raises(ArchiveLimitError):
        tables.extract_text(archive)
