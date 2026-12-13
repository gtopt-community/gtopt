# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reader of table screenshots (synthetic images, no PDF, no network)."""

from __future__ import annotations

# Tests drive the private helpers directly.
# pylint: disable=protected-access

import subprocess
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from leap2gtopt import pdf_tables
from leap2gtopt.pdf_tables import (
    TableReadError,
    extract_page_images,
    ink_mask,
    parse_ppm,
    read_number,
    read_table,
)
from leap2gtopt.tests.table_images import (
    INK,
    PAPER,
    draw_text,
    render_table,
    to_ppm,
)


def _cell(text: str, gap: int = 1) -> np.ndarray:
    img = np.zeros((15, 60, 3), dtype=np.uint8)
    img[:] = PAPER
    draw_text(img, 3, 3, text, INK, gap)
    return ink_mask(img)


def test_parse_ppm_roundtrip_and_comments() -> None:
    img = np.arange(2 * 3 * 3, dtype=np.uint8).reshape(2, 3, 3)
    assert (parse_ppm(to_ppm(img)) == img).all()
    commented = b"P6\n# a comment\n3 2\n255\n" + img.tobytes()
    assert (parse_ppm(commented) == img).all()


@pytest.mark.parametrize(
    ("data", "msg"),
    [
        (b"P5\n1 1\n255\n\x00", "not an 8-bit P6"),
        (b"P6\n1 1\n65535\n" + b"\x00" * 6, "not an 8-bit P6"),
        (b"P6\n2 2\n255\n\x00\x00", "truncated PPM pixel"),
        (b"P6\n2 ", "truncated PPM header"),
    ],
)
def test_parse_ppm_errors(data: bytes, msg: str) -> None:
    with pytest.raises(TableReadError, match=msg):
        parse_ppm(data)


@pytest.mark.parametrize("text", ["0.1", "23.4", "567.8", "9.6", "-"])
def test_read_number(text: str) -> None:
    assert read_number(_cell(text), "cell") == text


def test_read_number_touching_glyphs() -> None:
    # No gap between glyphs: runs wider than one glyph are split.
    assert read_number(_cell("110.4", gap=0), "cell") == "110.4"
    assert read_number(_cell("2803.6", gap=0), "cell") == "2803.6"


def test_read_number_errors() -> None:
    blob = np.zeros((9, 6), dtype=bool)
    blob[:, :] = True
    with pytest.raises(TableReadError, match="unknown glyph"):
        read_number(blob, "here")
    wide = np.ones((9, 12), dtype=bool)
    with pytest.raises(TableReadError, match="cannot split a 12 px"):
        read_number(wide, "here")
    with pytest.raises(TableReadError, match="empty cell"):
        read_number(np.zeros((9, 5), dtype=bool), "here")
    flat = np.zeros((9, 9), dtype=bool)
    flat[4, :] = True
    with pytest.raises(TableReadError, match="flat mark"):
        read_number(flat, "here")


def test_classify_without_templates(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(pdf_tables, "_templates", lambda: ())
    assert pdf_tables._classify(np.ones((9, 3), dtype=bool)) == ("?", 10**6, 10**6)


def test_distance_shapes() -> None:
    a = np.ones((9, 3), dtype=bool)
    assert pdf_tables._distance(a, np.ones((8, 3), dtype=bool)) == 10**6
    assert pdf_tables._distance(a, np.ones((9, 6), dtype=bool)) == 10**6
    assert pdf_tables._distance(a, np.ones((9, 4), dtype=bool)) == 9
    assert pdf_tables._trim(np.zeros((9, 3), dtype=bool)).shape == (9, 0)


def test_read_table_with_selection_and_bands() -> None:
    rows = [
        (0, ["12.5", "-"]),
        (1, ["7.0", "33.1"]),
        (2, ["5.5", "880.0"]),
        (0, ["25.0", "913.1"]),
    ]
    img = render_table((200, 120), ["2030", "2050"], rows, selected=(1, 1))
    got = read_table(img, 2, "t")
    assert [r.cells for r in got] == [("2030", "2050")] + [tuple(c) for _, c in rows]
    assert [r.label_x for r in got[1:]] == [4, 16, 28, 4]
    assert got[1].right_edges == got[0].right_edges


def test_read_table_too_few_cells() -> None:
    img = render_table((200, 60), ["2030", "2050"], [(0, ["1.0"])], selected=None)
    with pytest.raises(TableReadError, match="expected a label and 2 numbers"):
        read_table(img, 2, "t")


def test_image_numbers() -> None:
    listing = (
        "page   num  type   width height\n"
        "--------------------------------\n"
        "  19     0 image     10    10\n"
        "  19     1 smask     10    10\n"
        "  19     2 image     20    20\n"
        "\n"
    )
    assert pdf_tables._image_numbers(listing) == [0, 2]


def test_extract_page_images(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    img = render_table((120, 60), ["2030"], [(0, ["1.0"])], selected=None)
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], **_kw: Any) -> subprocess.CompletedProcess[str]:
        calls.append(cmd)
        if "-list" in cmd:
            listing = "h\n-\n 7 0 image\n 7 1 smask\n 7 2 image\n"
            return subprocess.CompletedProcess(cmd, 0, listing, "")
        prefix = Path(cmd[-1])
        (prefix.parent / "img-000.ppm").write_bytes(to_ppm(img))
        (prefix.parent / "img-001.ppm").write_bytes(to_ppm(img))
        return subprocess.CompletedProcess(cmd, 0, b"", b"")

    monkeypatch.setattr(pdf_tables.shutil, "which", lambda _exe: "/bin/pdfimages")
    monkeypatch.setattr(pdf_tables.subprocess, "run", fake_run)
    images = extract_page_images(tmp_path / "doc.pdf", 7)
    assert len(images) == 1  # the mask is dropped, image 2 was not written
    assert (images[0] == img).all()
    assert calls[0][:6] == ["/bin/pdfimages", "-list", "-f", "7", "-l", "7"]


def test_extract_page_images_needs_poppler(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(pdf_tables.shutil, "which", lambda _exe: None)
    with pytest.raises(TableReadError, match="pdfimages"):
        extract_page_images(Path("x.pdf"), 1)


def test_small_selection_is_not_flattened() -> None:
    img = np.zeros((20, 20, 3), dtype=np.uint8)
    img[:] = PAPER
    img[5:8, 5:8] = (0x00, 0x78, 0xD7)  # 9 px: a ClearType fringe, not a cell
    assert (pdf_tables._flatten_selection(img) == img).all()
