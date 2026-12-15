# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the numbers of a results table that a PDF holds as a screenshot.

The SEI LEAP training exercises print their answer tables as LEAP screen
captures (raster images, no PDF text).  This module reads them without an
OCR engine, deterministically:

1. ``pdfimages`` (poppler-utils) extracts the embedded image as PPM;
2. :func:`ink_mask` separates text from the cell backgrounds (flat colour
   areas, including LEAP's blue selected cell and its dotted focus frame);
3. :func:`read_table` cuts the mask into rows (horizontal ink bands) and
   cells (ink runs separated by wide gaps); the last ``ncols`` cells of a
   row are the numbers, the first one gives the label's indentation (the
   tree depth of the branch);
4. :func:`read_number` splits a cell into glyphs (ink column runs; runs
   wider than one glyph are split where the templates fit best) and
   matches every glyph against :data:`GLYPHS`, the bitmaps of the table
   font's digits (LEAP 2020, Segoe UI 9 pt at 96 dpi with ClearType,
   binarised).  A glyph that matches no template closely and unambiguously
   raises :class:`TableReadError` -- the reader never guesses.

The templates are the shapes of a font's digits, not data of any document.
"""

from __future__ import annotations

import shutil
import subprocess
import tempfile
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path

import numpy as np
import numpy.typing as npt
from scipy import ndimage

__all__ = [
    "GLYPHS",
    "TableReadError",
    "TableRow",
    "extract_page_images",
    "ink_mask",
    "parse_ppm",
    "read_number",
    "read_table",
]

# LEAP's selected-cell background and the minimum area of a selection.
_SELECTION_RGB = (0x00, 0x78, 0xD7)
_SELECTION_MIN_AREA = 100
# Ink: max per-channel contrast against the local background, 0..1.
_INK_THRESHOLD = 0.45
# Glyph matching: largest Hamming distance accepted, in pixels.
_MAX_DISTANCE = 3
# Flat areas smaller than this (pixels) are solid ink, not background.
_MIN_BACKGROUND_AREA = 40
# Ink runs farther apart than this (pixels) belong to different cells.
_CELL_GAP = 5
# Ink bands lower than this (pixels) are frame lines, not text rows.
_MIN_ROW_HEIGHT = 5
_MAX_GLYPH_WIDTH = 7

# Digit glyphs, 9 rows each ('#' ink, '.' paper, rows separated by '/'),
# one or more variants per character (ClearType renders a glyph slightly
# differently on LEAP's blue selected cell).  "." is the decimal point, as
# it sits in a 9-row digit cell.
GLYPHS: dict[str, tuple[str, ...]] = {
    ".": (
        "./././././././#/#",
        "../../../../../../../##/##",
    ),
    "0": (
        "..###../.##.##./.#...##/##...##/##...##/##...##/##...#./.##.##./..###..",
        "..####./.##..#./.#...##/.#...##/##...##/.#...##/.#...##/.##..#./..###..",
    ),
    "1": ("..##/####/..##/..##/..##/..##/..##/..##/..##",),
    "2": (
        ".####./.#..##/.....#/....##/....#./..##../.##.../.#..../######",
        "####../#..##./....#./....#./...#../.##.../##..../#...../######",
    ),
    "3": (
        "####./...##/...##/...##/####./...##/....#/...##/####.",
        "####./#..##/....#/...##/.###./...##/....#/#..##/####.",
    ),
    "4": (
        "....##./...###./...###./..#.##./.##.##./##..##./#######/....##./....##.",
        "....##./...###./...###./..####./.##.##./.#..##./#######/....##./....##.",
    ),
    "5": ("#####/##.../##.../####./...##/....#/....#/#..##/####.",),
    "6": (
        "..####./.##..../.#...../.#####./###..#./##...##/.#...##/.##..#./..###..",
        "..###./.#..../#...../#####./##..##/#...##/#...##/##..#./.####.",
    ),
    "7": (
        "#######/.....#./....##./....#../...##../...#.../..##.../..##.../..#....",
        "######/....#./...##./...#../..##../..#.../..#.../.##.../.##...",
    ),
    "8": (
        "..###../.##.##./.#...#./.##.##./..###../.#...#./##...##/.#...#./.#####.",
        "..###../.##..#./.#...#./.##..#./..###../.##..#./##...##/.#...##/..####.",
    ),
    "9": (
        "..###../.#..##./##...#./##...##/.#..###/.#####./.....#./....##./.####..",
        ".###../##..#./#...##/#...##/##..##/.#####/....#./...##./####..",
    ),
}


class TableReadError(ValueError):
    """A table image could not be read unambiguously."""


@dataclass(frozen=True)
class TableRow:
    """One text row of a table image."""

    label_x: int  # left edge of the label: the indentation
    cells: tuple[str, ...]  # the numeric cells, as printed ("12.5", "-")
    right_edges: tuple[int, ...]  # right ink edge of every numeric cell


def parse_ppm(data: bytes) -> np.ndarray:
    """A binary PPM (``P6``, 8 bit) as an ``(h, w, 3)`` uint8 array."""
    fields: list[bytes] = []
    pos = 0
    while len(fields) < 4:
        while pos < len(data) and data[pos : pos + 1].isspace():
            pos += 1
        if data[pos : pos + 1] == b"#":
            pos = data.index(b"\n", pos) + 1
            continue
        end = pos
        while end < len(data) and not data[end : end + 1].isspace():
            end += 1
        if end == pos:
            raise TableReadError("truncated PPM header")
        fields.append(data[pos:end])
        pos = end
    if fields[0] != b"P6" or fields[3] != b"255":
        raise TableReadError(f"not an 8-bit P6 PPM: {fields[0]!r} max {fields[3]!r}")
    width, height = int(fields[1]), int(fields[2])
    body = data[pos + 1 : pos + 1 + width * height * 3]
    if len(body) != width * height * 3:
        raise TableReadError("truncated PPM pixel data")
    return np.frombuffer(body, dtype=np.uint8).reshape(height, width, 3)


def _image_numbers(listing: str) -> list[int]:
    """Numbers of the real images in ``pdfimages -list`` output (no masks)."""
    out = []
    for line in listing.splitlines()[2:]:
        fields = line.split()
        if len(fields) > 2 and fields[2] == "image":
            out.append(int(fields[1]))
    return out


def extract_page_images(pdf: Path, page: int) -> list[np.ndarray]:
    """Every image of one PDF page as RGB (``pdfimages``; soft masks dropped)."""
    exe = shutil.which("pdfimages")
    if exe is None:
        raise TableReadError("pdfimages (poppler-utils) is needed to read the PDF")
    pages = ["-f", str(page), "-l", str(page)]
    listing = subprocess.run(  # noqa: S603 - argument list, no shell
        [exe, "-list", *pages, str(pdf)], check=True, capture_output=True, text=True
    ).stdout
    with tempfile.TemporaryDirectory(prefix="leap_pdf_") as tmp:
        subprocess.run(  # noqa: S603 - argument list, no shell
            [exe, *pages, str(pdf), f"{tmp}/img"], check=True, capture_output=True
        )
        return [
            parse_ppm((Path(tmp) / f"img-{num:03d}.ppm").read_bytes())
            for num in _image_numbers(listing)
            if (Path(tmp) / f"img-{num:03d}.ppm").is_file()
        ]


def _uniform(rgb: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """(background pixels, pixels of a background colour that touch one).

    Background = pixels whose 3x3 neighbourhood is one colour, in areas of
    at least ``_MIN_BACKGROUND_AREA`` pixels.
    """
    height, width = rgb.shape[:2]
    pad = np.pad(rgb, ((1, 1), (1, 1), (0, 0)), mode="edge")
    same = np.ones((height, width), dtype=bool)
    for dy in range(3):
        for dx in range(3):
            same &= (pad[dy : dy + height, dx : dx + width] == rgb).all(axis=2)
    # Background areas are large; a few solid pixels where strokes meet are not.
    labels, count = ndimage.label(same)
    if count:
        areas = np.bincount(labels.ravel())
        areas[0] = 0
        same = areas[labels] >= _MIN_BACKGROUND_AREA
    pad_same = np.pad(same, 1)
    touch = same.copy()
    for dy in range(3):
        for dx in range(3):
            nb_col = pad[dy : dy + height, dx : dx + width]
            touch |= pad_same[dy : dy + height, dx : dx + width] & (nb_col == rgb).all(
                axis=2
            )
    return same, touch


def _flatten_selection(rgb: np.ndarray) -> np.ndarray:
    """Paint the dotted focus frame of a selected cell in the selection blue."""
    sel = (rgb == np.array(_SELECTION_RGB, dtype=np.uint8)).all(axis=2)
    labels, _count = ndimage.label(sel)
    out = rgb.copy()
    for box in ndimage.find_objects(labels):
        if box is None:
            continue
        rows, cols = box
        if (rows.stop - rows.start) * (cols.stop - cols.start) < _SELECTION_MIN_AREA:
            continue
        # The dotted frame sits on the outer one or two pixel rings.
        ring = np.zeros(rgb.shape[:2], dtype=bool)
        ring[rows, cols] = True
        inner = np.zeros_like(ring)
        inner[rows.start + 2 : rows.stop - 2, cols.start + 2 : cols.stop - 2] = True
        out[ring & ~inner] = _SELECTION_RGB
    return out


def ink_mask(rgb: np.ndarray) -> np.ndarray:
    """Boolean text mask of a screenshot with flat-coloured backgrounds."""
    flat = _flatten_selection(rgb).astype(np.int16)
    same, touch = _uniform(flat)
    _dist, (iy, ix) = ndimage.distance_transform_edt(~same, return_indices=True)
    background = flat[iy, ix]
    scale = np.maximum(background, 255 - background).clip(1)
    ink = (np.abs(flat - background) / scale).max(axis=2)
    return (ink > _INK_THRESHOLD) & ~touch


def _runs(flags: npt.ArrayLike, gap: int) -> list[tuple[int, int]]:
    """``[start, stop)`` runs of True, merging runs closer than ``gap``."""
    idx = np.flatnonzero(flags)
    if idx.size == 0:
        return []
    runs: list[tuple[int, int]] = []
    start = prev = int(idx[0])
    for i in idx[1:]:
        if i - prev > gap:
            runs.append((start, prev + 1))
            start = int(i)
        prev = int(i)
    runs.append((start, prev + 1))
    return runs


def _bitmap(rows: tuple[str, ...] | str) -> np.ndarray:
    lines = rows.split("/") if isinstance(rows, str) else list(rows)
    return np.array([[c == "#" for c in line] for line in lines], dtype=bool)


@lru_cache(maxsize=1)
def _templates() -> tuple[tuple[str, np.ndarray], ...]:
    return tuple(
        (char, _bitmap(variant))
        for char, variants in GLYPHS.items()
        for variant in variants
    )


def _distance(glyph: np.ndarray, tmpl: np.ndarray) -> int:
    """Hamming distance at the best horizontal alignment (widths within 1)."""
    if glyph.shape[0] != tmpl.shape[0]:
        return 10**6
    wg, wt = glyph.shape[1], tmpl.shape[1]
    if abs(wg - wt) > 1:
        return 10**6
    width = max(wg, wt)
    best = 10**6
    for og in range(width - wg + 1):
        for ot in range(width - wt + 1):
            a = np.zeros((glyph.shape[0], width), dtype=bool)
            b = np.zeros_like(a)
            a[:, og : og + wg] = glyph
            b[:, ot : ot + wt] = tmpl
            best = min(best, int(np.count_nonzero(a ^ b)))
    return best


def _trim(glyph: np.ndarray) -> np.ndarray:
    cols = np.flatnonzero(glyph.any(axis=0))
    if cols.size == 0:
        return glyph[:, :0]
    return glyph[:, cols[0] : cols[-1] + 1]


def _classify(glyph: np.ndarray) -> tuple[str, int, int]:
    """(char, distance, runner-up distance of another char)."""
    best: dict[str, int] = {}
    for char, tmpl in _templates():
        dist = _distance(glyph, tmpl)
        if dist < best.get(char, 10**6):
            best[char] = dist
    ranked = sorted(best.items(), key=lambda kv: kv[1])
    if not ranked:
        return "?", 10**6, 10**6
    runner = ranked[1][1] if len(ranked) > 1 else 10**6
    return ranked[0][0], ranked[0][1], runner


def _read_run(run: np.ndarray, where: str) -> tuple[str, int]:
    """Characters of one ink run (one glyph or several touching ones).

    An exact template match is taken at once.  Otherwise the run is also
    read as touching glyphs (leftmost one + the rest, recursively) and the
    reading with the smallest total distance wins, so a decimal point
    touching a digit is not swallowed by a near match of the digit.
    """
    char, dist, runner = _classify(run)
    if dist == 0:
        return char, dist
    best: tuple[str, int] | None = None
    if dist <= _MAX_DISTANCE and runner > dist:
        best = (char, dist)
    for cut in range(1, min(_MAX_GLYPH_WIDTH + 1, run.shape[1])):
        left, right = _trim(run[:, :cut]), _trim(run[:, cut:])
        try:
            lchars, ldist = _read_run(left, where)
            if len(lchars) != 1:
                continue
            rchars, rdist = _read_run(right, where)
        except TableReadError:
            continue
        cand = (lchars + rchars, ldist + rdist)
        # Smallest distance first, then the fewest glyphs.
        if best is None or (cand[1], len(cand[0])) < (best[1], len(best[0])):
            best = cand
    if best is None:
        if run.shape[1] <= _MAX_GLYPH_WIDTH:
            raise TableReadError(
                f"{where}: unknown glyph (best {char!r} at distance {dist}, "
                f"runner-up at {runner})"
            )
        raise TableReadError(f"{where}: cannot split a {run.shape[1]} px ink run")
    return best


def read_number(mask: np.ndarray, where: str) -> str:
    """The text of one numeric cell (digits, '.', or a lone '-')."""
    rows = np.flatnonzero(mask.any(axis=1))
    if rows.size == 0:
        raise TableReadError(f"{where}: empty cell")
    cols = np.flatnonzero(mask.any(axis=0))
    cell = mask[rows[0] : rows[-1] + 1, cols[0] : cols[-1] + 1]
    if cell.shape[0] <= 2:
        if 3 <= cell.shape[1] <= 6 and cell.all():
            return "-"
        raise TableReadError(f"{where}: a flat mark that is not a dash")
    text = ""
    for start, stop in _runs(cell.any(axis=0), 1):
        text += _read_run(cell[:, start:stop], where)[0]
    return text


def read_table(rgb: np.ndarray, ncols: int, where: str) -> list[TableRow]:
    """Rows of a table screenshot: label indentation + ``ncols`` numbers."""
    mask = ink_mask(rgb)
    out: list[TableRow] = []
    for y0, y1 in _runs(mask.any(axis=1), 1):
        if y1 - y0 < _MIN_ROW_HEIGHT:
            continue
        band = mask[y0:y1]
        cells = _runs(band.any(axis=0), _CELL_GAP)
        if len(cells) < ncols + 1:
            raise TableReadError(
                f"{where}: row at y={y0} has {len(cells)} ink cells, "
                f"expected a label and {ncols} numbers"
            )
        texts = []
        for col, (x0, x1) in enumerate(cells[-ncols:]):
            texts.append(
                read_number(band[:, x0:x1], f"{where}, row y={y0}, column {col + 1}")
            )
        out.append(
            TableRow(
                label_x=cells[0][0],
                cells=tuple(texts),
                right_edges=tuple(x1 for _x0, x1 in cells[-ncols:]),
            )
        )
    return out
