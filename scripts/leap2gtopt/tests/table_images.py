# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic LEAP table screenshots for the pdf_tables / freedonia tests.

Draws digits with the reader's own glyph templates on flat-coloured row
bands, like a LEAP results table: numbers right-aligned under the year
headers, labels indented by tree depth, one selected (blue) cell with a
dotted focus frame.  Labels are drawn as a short digit run (the reader
only looks at where a label starts).  All values are made up.
"""

from __future__ import annotations

from collections.abc import Sequence

import numpy as np

from leap2gtopt.pdf_tables import GLYPHS, _bitmap

PAPER = (255, 255, 255)
BANDS = ((0xD6, 0xE9, 0xD6), (0xE2, 0xED, 0xFA), (0xFF, 0xFF, 0xD5), PAPER)
TOTAL_BG = (0xCC, 0xCC, 0xCE)
INK = (0, 0, 0)
SELECTED = (0x00, 0x78, 0xD7)
FOCUS = (0xFF, 0x87, 0x28)
ROW_PITCH = 22
COL_PITCH = 50
TOP = 6


def text_width(text: str, gap: int = 1) -> int:
    """Pixel width of ``text`` drawn by :func:`draw_text`."""
    widths = [4 if c == "-" else _bitmap(GLYPHS[c][0]).shape[1] for c in text]
    return sum(widths) + gap * (len(text) - 1)


def draw_text(
    img: np.ndarray,
    x: int,
    y: int,
    text: str,
    color: tuple[int, int, int] = INK,
    gap: int = 1,
) -> int:
    """Draw ``text`` with its left edge at ``x``, top at ``y``; returns the end x."""
    for char in text:
        if char == "-":
            img[y + 4, x : x + 4] = color
            x += 4 + gap
            continue
        glyph = _bitmap(GLYPHS[char][0])
        h, w = glyph.shape
        img[y : y + h, x : x + w][glyph] = color
        x += w + gap
    return x - gap


def render_table(
    size: tuple[int, int],
    header: Sequence[str],
    rows: Sequence[tuple[int, Sequence[str]]],
    selected: tuple[int, int] | None = (0, 0),
) -> np.ndarray:
    """An RGB table image of ``size`` (width, height).

    ``rows``: ``(depth, cells)`` per body row (the last one gets the grey
    "Total" band); ``selected``: (body row, column) drawn as LEAP's selected
    cell, or None.
    """
    width, height = size
    img = np.zeros((height, width, 3), dtype=np.uint8)
    img[:] = PAPER
    ncols = len(header)
    right = [width - 8 - COL_PITCH * (ncols - 1 - c) for c in range(ncols)]

    def line(y: int, label_x: int, cells: Sequence[str], text_color=INK) -> None:
        draw_text(img, label_x, y, "1", text_color)
        for col, cell in enumerate(cells):
            draw_text(img, right[col] - text_width(cell), y, cell, text_color)

    line(TOP, 4, header)
    for i, (depth, cells) in enumerate(rows):
        y = TOP + ROW_PITCH * (i + 1)
        band = TOTAL_BG if i == len(rows) - 1 else BANDS[depth % len(BANDS)]
        img[y - 6 : y + 15, :] = band
        line(y, 4 + 12 * depth, cells)
        if selected is not None and selected[0] == i:
            col = selected[1]
            x0, x1 = right[col] - 40, right[col] + 4
            img[y - 6 : y + 15, x0:x1] = SELECTED
            img[y - 6, x0:x1:2] = FOCUS
            img[y - 6 : y + 15 : 2, x0] = FOCUS
            img[y + 13, x0 + 1 : x1 : 2] = FOCUS
            cell = cells[col]
            draw_text(img, right[col] - text_width(cell), y, cell, PAPER)
    return img


def to_ppm(img: np.ndarray) -> bytes:
    """``img`` as a binary PPM."""
    h, w = img.shape[:2]
    return b"P6\n%d %d\n255\n" % (w, h) + img.tobytes()
